// Debug level pick: a level clicked on the panel's DEBUG page loads at once from the front end or a level, as the
// book's story start does: the session for one player, the level, then straight into the load state.
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <string>

#include "app/menu.h"
#include "core/log.h"
#include "net/net.h"
#include "xdk/hle.h"

using namespace kernel;

void PickPump(X86Context& ctx, bool in_game);   // host-owned pickups (below)
namespace {

// a LevelFlow entry
constexpr uint32_t kLevelName = 0x0;
constexpr uint32_t kLevelSublevel = 0x4;
// the state machine: its current state, the states a pick loads from and the load state (NewLoadShow)
constexpr hle::Va kCurrentState = SYM(CurrentState);
constexpr hle::Va kFrontEndState = SYM(FrontEndState);
constexpr hle::Va kGameState = SYM(GameState);
constexpr hle::Va kLoadState = SYM(LoadState);
// a state's vtable: Enter() returns a transition to take at once or 0, Exit(next) ret 4
constexpr uint32_t kStateEnter = 0x4;
constexpr uint32_t kStateExit = 0x8;
constexpr uint32_t kTransitionTarget = 0x8;
// NewLoadShow's single player start, thiscall(level) ret 4, the level being the name buffer SetLevel fills
constexpr hle::Va kLoadSinglePlayer = SYM(LoadSinglePlayer);
constexpr hle::Va kCurrentLevel = SYM(CurrentLevel);
// the front end's session: thiscall reset, thiscall commit; its first player as the story start fills it
constexpr hle::Va kSession = SYM(Session);
constexpr hle::Va kResetSession = SYM(ResetSession);
constexpr hle::Va kCommitSession = SYM(CommitSession);
constexpr uint32_t kSessionHuman = 0x0;  // 0 commits the player as computer controlled
constexpr uint32_t kSessionCharacter = 0x1;  // the level's character code
constexpr uint32_t kSessionProfile = 0x10;
constexpr uint32_t kSessionActive = 0x14;
constexpr uint32_t kSessionPlayers = 0x554;  // players made, committed to 0x65EAF4
constexpr uint32_t kSessionMapPlayers = 0x558;  // picks the m2 or m4 maps, committed to 0x65EAC0
constexpr hle::Va kCurrentProfile = SYM(CurrentProfile);
// cdecl(name, sublevel): the level's character code; SetLevel
constexpr hle::Va kLevelCharacter = SYM(LevelCharacter);
constexpr hle::Va kSetLevel = SYM(SetLevel);
// 0 single player; 1 when a story start sets the level
constexpr hle::Va kGameMode = SYM(GameMode);
constexpr hle::Va kStoryStart = SYM(StoryStart);

// (v41): move a creature this PC does not own (a bot / puppet copy) to `p` the engine's own way. Read in the recompiled game 12/05:
//   sub_000879C0(this = [creature+0xC], vec3* d) subtracts d from EVERY position the creature keeps: sub_001EBF20 (every bone matrix, the physics
//   body through sub_000D0BB0 = 12 position vectors + its ground tracker sub_000D3F60, the object at +0x14, +0x20), the five objects at +0x78, +0x7C,
//   +0x84, +0x90, +0x94 (among them the animation mover, sub_002388A0: its own position at +0x1C4) and its own vectors at +0x44, +0x16C, +0x178.
// Why: the engine's set-position (0x1EB490) writes creature+0x4C and resets the body, nothing else. The mover of a STANDING creature puts the body
// back at the mover's own position every frame (sub_00238910 -> body set-matrix sub_000D0F50; write trap 12/05: 34 writes in 37 frames), so a copy
// whose owner stood still went back to its old place after every hard set, 4 times a second, for as long as the owner stood (DS5 hard set bursts).
// A body standing on a parent matrix (body+0x98) keeps a LOCAL matrix that a world shift leaves alone (the parent shifts with the world there): for
// that case the body's own set-matrix is called with the new world matrix, as the mover does. false = not the layout this was read from (old path).
bool MoveCreature(X86Context& ctx, uint32_t a, const float p[3]) {
    auto ok = [](uint32_t v) { return v >= 0x80000000u && v < 0x87FFF000u; };
    uint32_t P = R32(a + 0xC); if (!ok(P)) return false;
    uint32_t body = R32(P + 0x10); if (!ok(body) || R32(body + 0x34) != a + 0x28) return false;
    for (uint32_t o : {0x14u, 0x20u, 0x78u, 0x7Cu, 0x84u, 0x90u, 0x94u}) if (!ok(R32(P + o))) return false;
    float cur[3], d[3]; std::memcpy(cur, HostPtr(a + 0x4C), 12);
    for (int k = 0; k < 3; k++) { d[k] = cur[k] - p[k]; if (!std::isfinite(d[k]) || std::fabs(d[k]) > 2000.f) return false; }
    uint32_t save = ctx.esp;
    ctx.esp -= 16; std::memcpy(HostPtr(ctx.esp), d, 12);
    ctx.ecx = P; CallGuest(ctx, 0x879C0, {ctx.esp});
    ctx.esp = save;
    std::memcpy(HostPtr(a + 0x4C), p, 12);
    if (R32(body + 0x98)) {
        ctx.esp -= 0x40; uint32_t m = ctx.esp; std::memcpy(HostPtr(m), HostPtr(a + 0x28), 48);
        ctx.ecx = body; CallGuest(ctx, 0xD0F50, {m, 0});
        ctx.esp = save;
    }
    return true;
}
void StartSession(X86Context& ctx, uint32_t name, uint32_t sublevel) {
    ctx.ecx = kSession;
    CallGuest(ctx, kResetSession, {});
    W32(kSession + kSessionProfile, R32(kCurrentProfile));
    W32(kSession + kSessionPlayers, 1);
    W32(kSession + kSessionMapPlayers, 1);
    G<uint8_t>(kSession + kSessionActive) = 1;
    uint32_t character = CallGuest(ctx, kLevelCharacter, {name, sublevel});
    char* slot = static_cast<char*>(HostPtr(kSession + kSessionCharacter));
    std::strcpy(slot, static_cast<const char*>(HostPtr(character)));
    G<uint8_t>(kSession + kSessionHuman) = 1;
    W32(kGameMode, 0);
    G<uint8_t>(kStoryStart) = 1;
    CallGuest(ctx, kSetLevel, {name, sublevel});
    ctx.ecx = kSession;
    CallGuest(ctx, kCommitSession, {});
}

// a Showdown session as the menus leave it (probe dump of a 2-player match): per player a 0x150 entry, then players / map size / level name
void BuildShowdownSession(X86Context& ctx, uint32_t mask, uint32_t bots) {
    net::NoteMatchHumans(__builtin_popcount(mask & ~bots & 0xFu) + __builtin_popcount(mask & 0xF0u));
    ctx.ecx = kSession;
    CallGuest(ctx, kResetSession, {});
    static const char* kChar[4] = {"msrd", "mctn", "msrd", "mctn"};
    int n = 0;
    uint32_t botmask = 0;
    uint32_t seats = net::PlanSession(mask, bots);   // A3: always: it also puts the seat tables back to the plain layout after a room where this PC was record 0 (seat 5-8, a dedicated server's room)
    if (net::BigLocal()) {   // my human is in slot >= 4: it is record 0, every other seat is an AI-class puppet (PLAYERS-RE s11 step 4)
        int L = net::PickLocalSlot();
        for (int r = 0; r < net::RecCount(); r++) {
            int sl = net::RecSlot(r); uint32_t e = kSession + 0x150 * uint32_t(r);
            W32(e + 0x10, uint32_t(r));
            bool human = r == 0;
            n++;
            G<uint8_t>(e) = human ? 1 : 0;
            const char* pc = net::CharacterCode(sl); char cb[8];
            if (pc) { cb[0] = 'm'; std::memcpy(cb + 1, pc, 3); cb[4] = 0; }
            std::strcpy(static_cast<char*>(HostPtr(e + 1)), pc ? cb : kChar[sl & 3]);   // v60 point 11: a person with no pick gets the SEAT's default on every PC (was the record index: records are local-first, so two PCs built the same person as Red on one, Christina on the other)
            if (sl >= 8) W32(e + 0x0C, net::RuleTeams() == 2 ? 2u : 0u);   // the house (a dedicated server's own record 0, no seat): team match = a native team of its own, never a 5th on a side
            else W32(e + 0x0C, net::RuleTeams() == 2 ? uint32_t(sl & 1) : uint32_t(sl & 3));
            W32(e + 0x14, 1); W32(e + 0x3C, 1); W32(e + 0x118, 9);
            std::strcpy(static_cast<char*>(HostPtr(e + 0x13A)), human ? "MPplayer" : "defaultbot");
        }
        for (int r = net::RecCount(); r < 4; r++) W32(kSession + 0x150 * uint32_t(r) + 0x118, 0xFFFFFFFFu);
        std::strcpy(static_cast<char*>(HostPtr(kSession + 0x540)), n > 2 ? "lvl_hng4" : "lvl_hng2");
        W32(kSession + kSessionPlayers, uint32_t(n));
        W32(kSession + kSessionMapPlayers, n > 2 ? 4 : 2);
        W32(kSession + 0x55C, 0x22);
        W32(kGameMode, 1);
        G<uint8_t>(kStoryStart) = 0;
        uint32_t humans = mask & 0xFFu;
        net::SetBotMask(seats & ~humans, humans & ~(1u << L));
        return;
    }
    for (int i = 0; i < 4; i++) {
        uint32_t e = kSession + 0x150 * uint32_t(i);
        W32(e + 0x10, uint32_t(i));
        if (mask & (1u << i)) {
            n++;
            G<uint8_t>(e) = 1;
            { const char* pc = net::CharacterCode(i); char cb[8]; if (pc) { cb[0] = 'm'; std::memcpy(cb + 1, pc, 3); cb[4] = 0; } std::strcpy(static_cast<char*>(HostPtr(e + 1)), pc ? cb : kChar[i]); if (pc) LOGR("session: slot %d plays %s", i, cb); }
            W32(e + 0x0C, net::RuleTeams() == 2 ? uint32_t(i & 1) : uint32_t(i));   // team / pool index: one per slot (free for all) or teams=2: slots 0+2 vs 1+3
            W32(e + 0x14, 1);
            W32(e + 0x3C, 1);
            W32(e + 0x118, 9);
            std::strcpy(static_cast<char*>(HostPtr(e + 0x13A)), "MPplayer");
        } else if (bots > 0 && n < 4) {   // a computer player in an empty slot: the entry as a human's but not committed as human
            bots--; n++; botmask |= 1u << i;
            G<uint8_t>(e) = 0;
            W32(e + 0x0C, net::RuleTeams() == 2 ? uint32_t(i & 1) : uint32_t(i));
            std::strcpy(static_cast<char*>(HostPtr(e + 1)), kChar[i]);
            W32(e + 0x14, 1);
            W32(e + 0x3C, 1);
            W32(e + 0x118, 9);
            std::strcpy(static_cast<char*>(HostPtr(e + 0x13A)), "defaultbot");
        } else {
            W32(e + 0x118, 0xFFFFFFFFu);
        }
    }
    std::strcpy(static_cast<char*>(HostPtr(kSession + 0x540)), n > 2 ? "lvl_hng4" : "lvl_hng2");
    W32(kSession + kSessionPlayers, uint32_t(n));
    W32(kSession + kSessionMapPlayers, n > 2 ? 4 : 2);
    W32(kSession + 0x55C, 0x22);
    W32(kGameMode, 1);
    G<uint8_t>(kStoryStart) = 0;
    uint32_t pup = mask & 0xF0u;   // humans in slots 4..7 are puppets on extra actors, not session records
    if (net::ExtraAI() > 0) botmask |= ((1u << std::min(net::ExtraAI(), 4)) - 1u) << 4;   // extras: computer actors in slots 4..7 (second factory pass)
    net::SetBotMask(botmask, pup);
}

// the state machine's own switch: the old state's Exit, then Enter down any transitions it takes at once
uint32_t SwitchState(X86Context& ctx, uint32_t from, uint32_t to) {
    ctx.ecx = from;
    CallGuest(ctx, R32(R32(from) + kStateExit), {to});
    for (;;) {
        ctx.ecx = to;
        uint32_t transition = CallGuest(ctx, R32(R32(to) + kStateEnter), {});
        if (!transition) return to;
        to = R32(transition + kTransitionTarget);
    }
}

// P7 / a queued engine move of a remote copy (net::TakeTeleport): the creature translated the engine's way (MoveCreature), else the engine's set-position
void ApplyTeleport(X86Context& ctx, int port) {
    uint32_t ctrl; float p[3];
    if (!net::TakeTeleport(port, &ctrl, p)) return;
    bool move = net::TeleportMove();
    if (ctrl < 0x80000000u || ctrl >= 0x87FFF000u) return;
    if (move) { bool ok = MoveCreature(ctx, ctrl, p); net::TeleportMoved(ok); if (ok) return; }   // refused (not the layout this was read from): the engine's set-position below, as before
    uint32_t save = ctx.esp;
    ctx.esp -= 16;
    std::memcpy(HostPtr(ctx.esp), p, 12);
    ctx.ecx = ctrl;
    CallGuest(ctx, 0x1EB490, {ctx.esp});
    ctx.esp = save;
}

}  // namespace

// G11 botframe (net.cpp g_cfg_botframe): called first in every viewport projection (fov.cpp). The frame's first one runs after every creature's body step and
// the camera, before the first draw list is drawn (RenderFrame 0x51D80 -> 0x51970 -> 0x524F0 at 0x51A0C / 0x51830 / 0x51ABE): the bot / puppet copies are put
// on their owner's place HERE, so the picture shows our place and nothing of their own AI's step. The projection's own registers (ecx = the viewport, its
// stack) are put back for it. botframe=0: only the drawn-place numbers (testmotion).
namespace game {
void CopiesBeforeRender(X86Context& ctx) {
    if (!net::Enabled()) return;
    uint32_t state = R32(kCurrentState);
    if (state == R32(kFrontEndState) || state == R32(kLoadState)) return;   // as the state hook's moves
    uint32_t mask = 0;
    if (net::BotFramePre(&mask)) {
        const uint32_t r[8] = {ctx.eax, ctx.ecx, ctx.edx, ctx.ebx, ctx.esp, ctx.ebp, ctx.esi, ctx.edi};
        for (int port = 0; port < net::MaxSlots() && port < 32; port++) if ((mask >> port) & 1) ApplyTeleport(ctx, port);
        ctx.eax = r[0]; ctx.ecx = r[1]; ctx.edx = r[2]; ctx.ebx = r[3]; ctx.esp = r[4]; ctx.ebp = r[5]; ctx.esi = r[6]; ctx.edi = r[7];
        net::BotFrameDrawn();
    }
    net::DrawnWatch();
}
}  // namespace game

// one step of the game's state machine, no arguments: on the front end or in a level a pick loads instead
X86_EXTERN_FUNC(__imp__sub_StateMachineStep);
X86_FUNC(sub_StateMachineStep) {
    net::HookAlive();
    if (net::Enabled() && net::ProbeActors()) net::FlagProbe();   // P10: log changes of the level/global flag tables (coopprobe=1)
    uint32_t state = R32(kCurrentState);
    bool loadable = state == R32(kFrontEndState) || state == R32(kGameState);
    if (net::RematchPending()) { static uint32_t lg = 0; if (lg++ % 120 == 0) LOGR("rematch pending: state %08X GameState %08X GameMode %u FrontEnd %08X", state, R32(kGameState), R32(kGameMode), R32(kFrontEndState)); }
    static int phase = 0;   // 1 = a rematch is on its way out through the front end
    if (net::DirectStartPending() && state != R32(kLoadState)) {   // menu-less Showdown start, from wherever the front end is
        uint32_t mask = 0, bots = 0;
        if (net::TakeDirectStart(&mask, &bots)) {
            LOGR("direct start from state %08X", state);
            phase = 0;   // this start replaces a rematch that was on its way (left the room and joined the next one within its 4 s)
            BuildShowdownSession(ctx, mask, bots);
            ctx.ecx = kSession;
            CallGuest(ctx, kCommitSession, {});
            uint32_t load = R32(kLoadState);
            net::RematchLoading();   // the pre-match pages need a few A presses
            ctx.ecx = load;
            CallGuest(ctx, 0x649D0, {kCurrentLevel});
            W32(kCurrentState, SwitchState(ctx, state, load));
            ctx.esp += 4;
            return;
        }
    }
    {   // a Showdown rematch: out through the front end first (the game's own teardown), then the load from there
        static uint32_t t_fe = 0;
        uint32_t now_ms = uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
        if (phase == 0 && R32(kGameMode) == 1 && state != R32(kLoadState) && state != R32(kFrontEndState) && net::TakeRematch()) {
            LOGR("rematch: leaving the arena through the front end (state %08X)", state);
            net::NoteTeardownEsp(ctx.esp);
            uint32_t fe = R32(kFrontEndState);
            W32(kCurrentState, SwitchState(ctx, state, fe));
            phase = 1; t_fe = now_ms;
            ctx.esp += 4;
            return;
        }
        if (phase == 1 && state == R32(kFrontEndState) && !net::RematchStillOn()) phase = 0;
        if (phase == 1 && state == R32(kFrontEndState) && now_ms - t_fe > 4000) {
            LOGR("rematch: front end up, loading the level");
            net::RematchLoading();
            phase = 0;
            { uint32_t m = 0, b = 0; if (net::TakeRematchSession(&m, &b)) BuildShowdownSession(ctx, m, b); }   // players who joined the room since the last START are in this one
            ctx.ecx = kSession;
            CallGuest(ctx, kCommitSession, {});
            uint32_t load = R32(kLoadState);
            ctx.ecx = load;
            CallGuest(ctx, 0x649D0, {kCurrentLevel});   // the GameMode 1 branch of the loader switch at 0x6BA40 (mode 0 = LoadSinglePlayer)
            W32(kCurrentState, SwitchState(ctx, state, load));
            ctx.esp += 4;
            return;
        }
    }
    if (((net::Enabled() && R32(kGameMode) == 1) || net::OfflineCheatsHook()) && state != R32(kFrontEndState) && state != R32(kLoadState)) {   // an admin / shop weapon (+ playtest cheats offline) for the local player: the creature's give-weapon call (vtable +0x104)
        uint32_t ctrl = net::LocalController();
        static uint32_t gl = 0;
        if (ctrl >= 0x80000000u && ctrl < 0x87FFF000u && ++gl % 4 == 0) {
            int w = net::TakeGiveWeapon();
            if (w >= 0) {
                uint32_t fn = R32(R32(ctrl) + 0x104);
                LOGR("give weapon: type %d to controller %08X via %08X", w, ctrl, fn);
                ctx.ecx = ctrl;
                uint32_t r = CallGuest(ctx, fn, {uint32_t(w), 0, 0, 1});
                LOGR("give weapon: returned %08X; %s", r, net::OwnedWeapons(ctrl).c_str());
            }
        }
        if (net::Enabled()) {   // G6: a copy of a seat 1-4 person gets the weapon its owner owns, the same give call
            uint32_t cc; int ct;
            if (net::TakeCopyGive(&cc, &ct) && cc >= 0x80000000u && cc < 0x87FFF000u) {
                ctx.ecx = cc;
                CallGuest(ctx, R32(R32(cc) + 0x104), {uint32_t(ct), 0, 0, 1});
                net::CopyGiveDone(cc, ct);
            }
            uint32_t pe, pf; int32_t pa; int pt;   // v60 point 12: a copy crouches / stands / rolls like its owner (engine calls 0x8FE10 / 0x8FF10 / 0x2242A0 / 0x224B50)
            if (net::TakePoseCmd(&pe, &pf, &pa, &pt) && pe >= 0x80000000u && pe < 0x87FFF000u) {
                ctx.ecx = pe;
                uint32_t r = pa >= 0 ? CallGuest(ctx, pf, {uint32_t(pa)}) : CallGuest(ctx, pf, {});
                net::PoseDone(pt, r);
            }
        }
    }
    PickPump(ctx, net::Enabled() && state != R32(kFrontEndState) && state != R32(kLoadState) && R32(kGameMode) == 1);
    net::GameStep(state == R32(kFrontEndState), state == R32(kLoadState));
    // the request stays pending while the level is still loading (it was taken and dropped there: a leave during the load left the player in the arena)
    if ((R32(kGameMode) == 1 || net::ExitAnyMode()) && state != R32(kFrontEndState) && state != R32(kLoadState) && net::TakeExitToMenu()) {   // leave the arena: the game's own quit request (bit 0 of the state requests, sub_0005DF40(0, 1)) fires its Multi -> FrontEnd transition
        uint32_t save = ctx.esp;
        CallGuest(ctx, 0x5DF40, {0, 1});
        ctx.esp = save;
        LOGR("session: leaving the arena through the game's quit request (state %08X)", state);
    }
    if (devtools::On()) {   // playtest dev tools: a rewind (F3) is the engine's own set-position + set-heading, in every mode
        if (state == R32(kFrontEndState) || state == R32(kLoadState)) devtools::OnLevelLoad();
        else {
            uint32_t ctrl; float p[3], heading;
            if (devtools::TakeTeleport(&ctrl, p, &heading)) {
                uint32_t save = ctx.esp;
                ctx.esp -= 16;
                std::memcpy(HostPtr(ctx.esp), p, 12);
                uint32_t vec = ctx.esp;
                ctx.ecx = ctrl;
                CallGuest(ctx, 0x1EB490, {vec});
                uint32_t hb; std::memcpy(&hb, &heading, 4);
                ctx.ecx = ctrl;
                CallGuest(ctx, 0x1EB4C0, {hb});
                ctx.esp = save;
                const float* m = static_cast<const float*>(HostPtr(ctrl + 0x28));
                LOGR("devtools: moved to (%.2f %.2f %.2f), asked heading %.3f, now forward (%.2f %.2f) = %.3f", double(m[9]), double(m[10]), double(m[11]), double(heading), double(m[6]), double(m[8]), std::atan2(double(m[6]), double(m[8])));
            }
        }
    }
    if (net::Enabled() && (state == R32(kFrontEndState) || state == R32(kLoadState))) net::ClearTeleports();   // controllers from the old level are gone
    if (int de = net::DeadEyeTestStep()) {   // suite: enter / leave the native Dead Eye state on the local player
        uint32_t c = net::LocalController();
        if (c >= 0x80000000u && c < 0x87FFF000u) {
            uint32_t save = ctx.esp;
            ctx.ecx = c;
            CallGuest(ctx, de == 1 ? 0x13E780 : 0x13E700, {});
            ctx.esp = save;
            LOGR("dead eye test: %s, time scale now %.3f, flag 675EA8 %u", de == 1 ? "entered" : "left", double(G<float>(0x406528)), unsigned(R32(0x675EA8) & 0xFF));
        } else LOGR("dead eye test: no local controller");
    }
    if (net::Enabled() && state != R32(kFrontEndState) && state != R32(kLoadState) && R32(kGameMode) == 1) {   // suite (ini testpoker): a native "completed hand" (sub_00139A40, thiscall actor, ret 4) with a Straight flush
        uint32_t pm = net::PokerTestStep();
        if (pm) {
            auto str = [&](uint32_t a) { std::string r; for (int i = 0; i < 31; i++) { char ch = char(G<uint8_t>(a + uint32_t(i))); if (!ch) break; r += ch; } return r; };
            static int logged = 0; int hand = 0;
            for (int i = 1; i < 45; i++) {   // the PokerHands table: name 0x676C80 + i*32, power / fx 0x6766C0 + i*32, value 0x677248[i-1]
                std::string nm = str(0x676C80 + uint32_t(i) * 32);
                if (nm.empty()) break;
                if (!logged) LOGR("poker test: hand %d '%s' fx '%s' value %.2f", i, nm.c_str(), str(0x6766C0 + uint32_t(i) * 32).c_str(), double(G<float>(0x677248 + uint32_t(i - 1) * 4)));
                if (!hand && nm.compare(0, 19, "hand_straight_flush") == 0) hand = i;
            }
            logged = 1;
            uint32_t n = R32(0x67592C);
            for (uint32_t ps = 0; ps < uint32_t(net::MaxSlots()); ps++) {
                if (!(pm & (1u << ps))) continue;
                uint32_t a = ps < n && n <= 16 ? R32(0x675930 + 4 * ps) : 0;
                if (a < 0x80000000u || a >= 0x87FFF000u || !hand) { if (pm != 0xFFu) LOGR("poker test: no actor for slot %u (actors %u) or no straight flush in the table (%d)", ps, n, hand); continue; }
                uint32_t blk = R32(a + 0x33C);
                LOGR("poker test: slot %u actor %08X completes hand %d now (+33C %08X, its +264 %08X)", ps, a, hand, blk, blk ? R32(blk + 0x264) : 0);
                uint32_t save = ctx.esp; ctx.ecx = a;
                CallGuest(ctx, 0x139A40, {uint32_t(hand)});
                ctx.esp = save;
                LOGR("poker test: done, +264 now %08X", blk ? R32(blk + 0x264) : 0);
            }
        }
    }
    if ((net::Enabled() || net::OfflineCheatsHook()) && state != R32(kFrontEndState) && state != R32(kLoadState)) {   // admin cheats (+ playtest cheats offline): no clip / speed / jump / freeze / bring = the engine set-position; bot KILL = native TakeDamage
        net::CheatsStep();
        for (int i = 0; i <= 8; i++) {
            uint32_t ctrl; float p[3];
            if (!net::TakeCheatTp(i, &ctrl, p)) continue;
            if (ctrl < 0x80000000u || ctrl >= 0x87FFF000u) continue;
            uint32_t save = ctx.esp;
            ctx.esp -= 16;
            std::memcpy(HostPtr(ctx.esp), p, 12);
            ctx.ecx = ctrl;
            CallGuest(ctx, 0x1EB490, {ctx.esp});
            ctx.esp = save;
        }
        uint32_t bhc;
        while (net::TakeBotKill(&bhc)) { float d = 100000.f; uint32_t raw; std::memcpy(&raw, &d, 4); uint32_t save = ctx.esp; ctx.ecx = bhc; CallGuest(ctx, 0x272090, {raw, 1, 0, 1, 0}); ctx.esp = save; }
        for (int guard = 0; guard < 8; guard++) {   // host: hits joined players landed on bots (their requests), through the same native TakeDamage
            float d = net::TakeBotHit(&bhc); if (!(d > 0.f)) break;
            uint32_t raw; std::memcpy(&raw, &d, 4); uint32_t save = ctx.esp; ctx.ecx = bhc; CallGuest(ctx, 0x272090, {raw, 1, 0, 1, 0}); ctx.esp = save;
        }
        {   // shots the host's bots fired: this PC pulls the trigger of their copies (Gun::PullTrigger with the aim point kept in the arms' own aim storage, arms + 0x7C)
            int from = 0; uint32_t bc, gun, victim; uint8_t fp[0x38]; float aim[3];
            auto InGuest = [](uint32_t a) { return a >= 0x80000000u && a < 0x87FFF000u; };
            for (int guard = 0; guard < net::MaxSlots() && net::TakeBotShot(&from, &bc, &gun, fp, aim, &victim); guard++) {
                uint32_t cr = R32(bc + 0xC), arms = InGuest(cr) ? R32(cr + 0x80) : 0;
                static int dn = 0;
                if (!InGuest(arms)) { if (dn++ < 12) LOGR("bots: shot for copy %08X: no arms (creature %08X)", bc, cr); continue; }
                uint32_t save = ctx.esp;
                if (R32(gun + 0x24) == 0) W32(gun + 0x24, 1);   // a copy's clip is nobody's business: the host's bot had the round
                uint32_t aimp = 0;
                if (victim) { W32(arms + 0x7C, 0); std::memcpy(HostPtr(arms + 0x80), aim, 12); aimp = arms + 0x7C; }   // AimTarget {matrix 0, world point}
                uint32_t vp = victim ? victim + 0x5C : 0u; std::memcpy(fp + 4, &vp, 4); std::memcpy(fp + 8, &aimp, 4);
                ctx.esp -= 0x40; std::memcpy(HostPtr(ctx.esp), fp, 0x38); uint32_t pp = ctx.esp;
                net::BotShotBegin(); ctx.ecx = gun; uint32_t pr = CallGuest(ctx, 0x15CF70, {pp}); net::BotShotEnd();
                if (dn++ < 12) LOGR("bots: shot for copy %08X: gun %08X state %u clip %d pulled, returned %u (aim %s)", bc, gun, R32(gun + 0x18), int(R32(gun + 0x24)), pr & 0xFF, victim ? "at the host's target" : "along the gun");
                ctx.esp = save;
            }
        }
        {   // kills the host credited to my player: the engine's own kill credit on my controller (vtable +0xD4, thiscall, the victim's actor; ret 4) fills the Dead Eye meter
            uint32_t kc, kv;
            for (int guard = 0; guard < 8 && net::TakeKillCredit(&kc, &kv); guard++) { uint32_t save = ctx.esp; ctx.ecx = kc; CallGuest(ctx, R32(R32(kc) + 0xD4), {kv}); ctx.esp = save; net::KillCreditDone(); }
        }
    }
    if (net::Enabled() && state != R32(kFrontEndState) && state != R32(kLoadState)) {   // R9.6 probes srvpark / testgoto: one creature moved the engine's own way
        uint32_t ctrl; float p[3];
        if (net::TakeProbeMove(&ctrl, p) && ctrl >= 0x80000000u && ctrl < 0x87FFF000u) {
            bool ok = MoveCreature(ctx, ctrl, p);
            if (!ok) { uint32_t save = ctx.esp; ctx.esp -= 16; std::memcpy(HostPtr(ctx.esp), p, 12); ctx.ecx = ctrl; CallGuest(ctx, 0x1EB490, {ctx.esp}); ctx.esp = save; }
            if (uint32_t hc = net::ProbeMoved(ctrl, ok)) {   // srvpark: down once, the native way (no attacker: no kill credit)
                float d = 100000.f; uint32_t raw; std::memcpy(&raw, &d, 4); uint32_t save = ctx.esp; ctx.ecx = hc; CallGuest(ctx, 0x272090, {raw, 1, 0, 1, 0}); ctx.esp = save;
                net::ProbeDown(hc);
            }
        }
    }
    if (net::Enabled() && state != R32(kFrontEndState) && state != R32(kLoadState)) {   // P7: engine set-position for remote players (sub_001EB490(this = creature, vec3*))
        net::SetWatchCtx(&ctx);
        net::BotFrameEnd();   // G11 botframe: counts the frame; a frame with no render gets its copies' moves here (the old order)
        for (int port = 0; port < net::MaxSlots(); port++) ApplyTeleport(ctx, port);   // every seat: it stopped at 4, so bots and players in seats 5-8 were never put where their owner has them
    }
    if (net::Enabled() && net::TestMount() && state != R32(kFrontEndState) && state != R32(kLoadState)) {   // P9 step 1: mount the nearest horse through the creature's mount call (vtable +0x128, ret 0xC)
        uint32_t ctrl = net::LocalController();
        static uint32_t mc = 0;
        if (ctrl >= 0x80000000u && ctrl < 0x87FFF000u && ++mc % 600 == 300) {
            uint32_t before = R32(ctrl + 0x74), fn = R32(R32(ctrl) + 0x128);
            ctx.ecx = ctrl;
            uint32_t r = CallGuest(ctx, fn, {0, 0, 1});
            LOGR("mount: nearest horse: ctrl %08X fn %08X mount %08X -> %08X (ret %08X)", ctrl, fn, before, R32(ctrl + 0x74), r);
        }
    }
    uint32_t entry = loadable ? app::TakeLevelPick() : 0;
    if (!entry) {
        __imp__sub_StateMachineStep(ctx, base);
        return;
    }
    StartSession(ctx, R32(entry + kLevelName), R32(entry + kLevelSublevel));
    uint32_t load = R32(kLoadState);
    ctx.ecx = load;
    CallGuest(ctx, kLoadSinglePlayer, {kCurrentLevel});
    W32(kCurrentState, SwitchState(ctx, state, load));
    ctx.esp += 4;  // ret
}

// FREEZE FIX (12/01, a rematch / leave froze the game for good): the front end's entry (sub_0005E910) closes the game's sound voices in
// sub_0009A930(this = sound manager [0x65B944]): every PAUSED voice is stopped (with a 4 s cap), but every voice still PLAYING is waited for
// until it ends, with no time limit (loop at 0x9A960: update, pump, Sleep(16), again). The game itself only ever leaves an arena through its
// pause page or results page, which pause every voice first (sub_00099210, from the Start handler 0x70980). Online the arena is left straight
// from play (rematch: our Multi -> FrontEnd switch; LEAVE MATCH / host left: the quit request), so the voices are still playing. A one-shot
// sound ends by itself; a sound that never ends - the fire loop of the poker power "cr_burningrage" (a completed Straight flush) on a burning
// cowboy - is waited for forever. Online, every voice still playing is paused here first (the native per-voice pause, sub_0009C5B0, repeats
// cleared), so the native code stops it as on the pause page path. suite_ui UIR2 forces it (ini testpoker); ini soundfix=0 = the old way.
X86_EXTERN_FUNC(__imp__sub_0009A930);
X86_FUNC(sub_0009A930) {
    uint32_t sm = R32(0x65B944);
    if (net::Enabled() && sm && ctx.ecx == sm) {
        bool fix = net::SoundStopFix();
        static int calls = 0; bool detail = calls++ < 3 || !fix;   // every voice by name: the first reloads of a run only (and always with the fix off)
        uint32_t slots = R32(sm + 8), n = 0;
        if (slots >= 0x10000u && slots < 0x87FFF000u) {
            for (uint32_t i = 0; i < 0x9C0 / 0x34; i++) {
                uint32_t v = slots + i * 0x34, obj = R32(v + 4);
                if (!obj || G<uint8_t>(v + 0x10)) continue;   // empty, or paused already: the native code stops those
                if (G<uint8_t>(obj + 0x40)) continue;          // not waited for by the native loop either
                uint32_t save = ctx.esp;
                uint32_t st = 0;
                if (R32(v)) { ctx.ecx = R32(v); st = CallGuest(ctx, 0x280580, {}); }
                if (detail && n < 16) LOGR("sound: voice %u still playing as the arena closes (voice %08X sound %08X state %X repeats %d | +8 %08X +18 %08X +1C %08X +20 %08X | snd +0 %08X +4 %08X +8 %08X +C %08X +3C %08X)%s", i, R32(v), obj, st, int(R32(v + 0x14)),
                                 R32(v + 8), R32(v + 0x18), R32(v + 0x1C), R32(v + 0x20), R32(obj), R32(obj + 4), R32(obj + 8), R32(obj + 0xC), R32(obj + 0x3C), fix ? ": paused so the front end stops it" : " (soundfix=0: left playing)");
                if (fix) { W32(v + 0x14, 0); ctx.ecx = v; CallGuest(ctx, 0x9C5B0, {}); }
                ctx.esp = save;
                n++;
            }
        }
        if (n && fix) LOGR("sound: %u voice(s) paused before the front end closes the voices (it waits for playing ones without a limit)", n);
        ctx.ecx = sm;
    }
    __imp__sub_0009A930(ctx, base);
}

// debug: the game's own message/assert printer (0x175B0): log what it is about to say (printf-style, first argument shown as text if it points at one)
X86_EXTERN_FUNC(__imp__sub_000175B0);
X86_FUNC(sub_000175B0) {
    static int msgs = 0;
    if (net::Enabled() && msgs++ < 200) {
        uint32_t fmt = R32(ctx.esp + 4), a1 = R32(ctx.esp + 8);
        const char* f = fmt && fmt < 0x4000000 ? static_cast<const char*>(HostPtr(fmt)) : "?";
        const char* s = a1 > 0x10000 && a1 < 0x4000000 ? static_cast<const char*>(HostPtr(a1)) : "";
        LOGR("guest msg: '%.120s' arg1 %08X '%.60s'", f, a1, s);
    }
    __imp__sub_000175B0(ctx, base);
}

// debug (bots): the AI state table loader: log the name it is asked for and the guest return addresses on the stack
X86_EXTERN_FUNC(__imp__sub_000F6BE0);
X86_FUNC(sub_000F6BE0) {
    if (net::Enabled()) {
        uint32_t nm = R32(ctx.esp + 4);
        const char* s = nm > 0x10000 && nm < 0x8000000 ? static_cast<const char*>(HostPtr(nm)) : "?";
        char rets[400]; rets[0] = 0; int n = 0;
        for (uint32_t i = 0; i < 160 && n < 14; i++) {
            uint32_t v = R32(ctx.esp + 4 * i);
            if (v > 0x11000 && v < 0x3C0000) { std::snprintf(rets + std::strlen(rets), 400 - std::strlen(rets), " %X", v); n++; }
        }
        LOGR("aistate: Get(\"%.40s\") rets:%s", s, rets);
    }
    __imp__sub_000F6BE0(ctx, base);
}

// The native Showdown match-end test (the MultiToMultiWin transition: bounty limit, fight timer, duel wins), thiscall,
// no stack arguments, al = end the match. Online the framework's own rules end a match, so it never fires.
X86_EXTERN_FUNC(__imp__sub_0006D1E0);
X86_FUNC(sub_0006D1E0) {
    if (net::LeavingArena()) { ctx.eax = 0; ctx.esp += 4; return; }
    if (net::OwnsMatch()) {
        net::NativeEndBlocked();
        ctx.eax = 0;
        ctx.esp += 4;
        return;
    }
    __imp__sub_0006D1E0(ctx, base);
}

// ---- host-owned pickups (the host decides drops so every PC sees the same pickups) ----
// The HOST is the only screen that rolls a kill drop and spawns a pickup; it broadcasts SPAWN{id,type,pos,amounts,card}. Clients never spawn locally
// (sub_00138E20 / sub_001547B0 are skipped there) and apply the host's events through the native spawn. Taking is arbitrated by the host: the host's
// own player + the bots take natively (and broadcast TAKEN); a client's player asks (TAKE_REQ), the host answers TAKEN{id,slot}, and only then does
// the owner run the native take (health/ammo/card apply to the real controller). Everyone else just removes the node.
namespace {
constexpr uint32_t kPkActive = 0x676370, kPkTail = 0x676374, kPkFreeHead = 0x676380, kPkFreeTail = 0x676384, kPkStatic = 0x676258, kPkStaticN = 0x676254, kPkTable = 0x676378;
struct PkRec { uint16_t id = 0; uint32_t node = 0; uint32_t type = 0; bool live = false; bool announced = true; uint32_t t0 = 0; uint8_t resent = 0; net::PickEv ev; };
PkRec g_pk[96];
int g_pk_n = 0;
uint16_t g_pk_next = 0x8000;
bool g_pk_applying = false;
uint32_t g_pk_grant_ms = 0, g_pk_req_ms[4096 / 64] = {};
uint32_t g_pk_static_done[128] = {};   // host: static pickups already taken (by id/32)
uint32_t g_pk_spawns = 0, g_pk_takes = 0;
bool g_pk_lastframe_load = true;
uint32_t g_pk_frames = 0;

uint32_t NowMs() { return uint32_t(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
bool InGuest(uint32_t a) { return a >= 0x80000000u && a < 0x87FFF000u; }
PkRec* PkFind(uint16_t id) { for (auto& r : g_pk) if (r.id == id && r.node) return &r; return nullptr; }
PkRec* PkByNode(uint32_t node) { for (auto& r : g_pk) if (r.node == node && r.live) return &r; return nullptr; }
PkRec* PkNew() { PkRec* r = &g_pk[g_pk_n++ % 96]; *r = PkRec(); return r; }
bool IsStatic(uint32_t node, uint32_t* idx) {
    uint32_t base = R32(kPkStatic), n = R32(kPkStaticN);
    if (!InGuest(base) || n > 4000 || node < base || node >= base + n * 0x170 || (node - base) % 0x170) return false;
    *idx = (node - base) / 0x170;
    return true;
}
// the same list surgery the game's own find does when a dynamic pickup is taken: out of the active list, onto the head of the free list
void PkRelease(X86Context& ctx, uint32_t node, bool dyn) {
    ctx.ecx = node;
    CallGuest(ctx, 0x150B50, {0});   // Deactivate(respawn = 0): active byte off, effect released
    if (!dyn) return;
    uint32_t head = R32(kPkActive), tail = R32(kPkTail);
    if (node == head) W32(kPkActive, R32(node + 0x170));
    if (node == tail) W32(kPkTail, R32(node + 0x174));
    uint32_t nx = R32(node + 0x170), pv = R32(node + 0x174);
    if (nx) W32(nx + 0x174, pv);
    if (pv) W32(pv + 0x170, nx);
    W32(node + 0x170, 0); W32(node + 0x174, 0);
    uint32_t fh = R32(kPkFreeHead);
    if (fh) {
        W32(node + 0x170, fh);
        uint32_t t = R32(fh + 0x174);
        W32(node + 0x174, t);
        if (t) W32(t + 0x170, node);
        W32(fh + 0x174, node);
        W32(kPkFreeHead, node);
    } else { W32(kPkFreeTail, node); W32(kPkFreeHead, node); }
}
bool InActiveList(uint32_t node) {
    int g = 0;
    for (uint32_t c = R32(kPkActive); c && g < 200; c = R32(c + 0x170), g++) if (c == node) return true;
    return false;
}
float RF(uint32_t a) { uint32_t v = R32(a); float f; std::memcpy(&f, &v, 4); return f; }
void DumpNode(const char* tag, uint32_t bn) { char b[400]; int o = 0; for (uint32_t k = 0x18; k <= 0x48; k += 4) o += std::snprintf(b + o, sizeof(b) - size_t(o), "%.2f ", double(RF(bn + k))); o += std::snprintf(b + o, sizeof(b) - size_t(o), "| d4: %.2f %.2f %.2f | a8 %08X", double(RF(bn + 0xD4)), double(RF(bn + 0xD8)), double(RF(bn + 0xDC)), R32(bn + 0xA8)); LOGR("pickups: %s node %08X +18..48: %s", tag, bn, b); }
void WF(uint32_t a, float f) { uint32_t v; std::memcpy(&v, &f, 4); W32(a, v); }
void PkTaken(uint32_t node, int slot, bool announce) {   // host: the node was taken by `slot` (natively, or after a request)
    uint32_t idx = 0;
    net::PickEv ev; ev.cmd = 3; ev.slot = uint8_t(slot);
    if (IsStatic(node, &idx)) {
        if (idx >= 4096) return;
        if (g_pk_static_done[idx / 32] & (1u << (idx % 32))) return;
        g_pk_static_done[idx / 32] |= 1u << (idx % 32);
        ev.id = uint16_t(idx); ev.type = R32(node + 0x10);
    } else {
        PkRec* r = PkByNode(node);
        if (!r) { LOGR("pickups: host take of an unknown node %08X by slot %d", node, slot); return; }
        r->live = false; r->ev.cmd = 3; r->ev.slot = uint8_t(slot); r->t0 = NowMs(); r->resent = 0;
        ev = r->ev; ev.cmd = 3; ev.slot = uint8_t(slot);
    }
    g_pk_takes++;
    LOGR("pickups: TAKEN id %u type %u by slot %d (#%u)", ev.id, ev.type, slot, g_pk_takes);
    if (announce) net::PickSend(ev, 3);
}
}  // namespace

// SpawnPickup (cdecl: pos*, type, a3, a4, a5; returns the node): the HOST spawns and announces; a CLIENT only runs it while applying a host event
X86_EXTERN_FUNC(__imp__sub_001547B0);
X86_FUNC(sub_001547B0) {
    // No pickup pool (Power ups OFF = devswitch nopowerups, PickupInit never ran): the native code takes node 0 and writes through it. The kill drop is
    // skipped below, but other spawners are not: a thrown dynamite's impact listener (0x16E890, event 9 sent by the dynamite object at 0x150601) spawns
    // type 0xF and faulted at 0x154A74 mov [esi+0xE8],al with esi = 0 (Deck 11/30 21:59, host, TDM, write guest 000000E8). Return no node, whatever the
    // role; the caller's launch (sub_00150BB0) is null-guarded below.
    if (net::PickTestSpawn() != 2 && (!R32(kPkTable) || (!R32(kPkFreeHead) && !R32(kPkActive)))) {   // testspawn=2 (dev): guard off, for the fail-before run
        static int n = 0;
        if (n++ < 20) LOGR("pickups: spawn type %u with no pickup pool (caller %08X): skipped, crash avoided", R32(ctx.esp + 8), R32(ctx.esp));
        ctx.eax = 0; ctx.esp += 4; return;
    }
    if (!net::PickHost() && !net::PickClient()) { __imp__sub_001547B0(ctx, base); return; }
    if (net::PickClient()) {
        if (g_pk_applying && R32(kPkTable)) { __imp__sub_001547B0(ctx, base); return; }
        static int n = 0;
        if (n++ < 20) LOGR("pickups: client suppressed a local spawn type %u (caller %08X)", R32(ctx.esp + 8), R32(ctx.esp));
        ctx.eax = 0;
        ctx.esp += 4;
        return;
    }
    if (!R32(kPkTable)) {   // the pickup system was never built (a level that skipped PickupInit): nothing to spawn into
        static int n = 0;
        if (n++ < 20) LOGR("pickups: spawn with no pickup table, skipped");
        ctx.eax = 0; ctx.esp += 4; return;
    }
    uint32_t sp = ctx.esp, pos = R32(sp + 4), type = R32(sp + 8), a3 = R32(sp + 12), a4 = R32(sp + 16), a5 = R32(sp + 20);
    if (type == 0xB) {   // the held slow-motion power-up scales time on ONE screen only: out until Dead Eye is host-synced (ABILITIES-RE 2)
        W32(sp + 8, 0xC); type = 0xC;
        static int n = 0;
        if (n++ < 10) LOGR("pickups: type 0xB (held power-up) replaced by 0xC online");
    }
    float mat[12]; for (int i = 0; i < 12; i++) mat[i] = RF(pos + 4 * uint32_t(i));   // arg 1 = a 3x4 transform (rotation rows + position), copied to node +0x18..+0x47
    float* p3 = mat + 9;
    __imp__sub_001547B0(ctx, base);
    uint32_t node = ctx.eax;
    if (!InGuest(node)) return;
    { static int dn = 0; if (dn++ < 6) DumpNode("after spawn", node); }
    PkRec* old = PkByNode(node);   // the pool was full: the game recycled its oldest active node
    uint16_t recycled = 0;
    if (old) { recycled = old->id; old->live = false; old->ev.cmd = 3; old->ev.slot = 255; old->t0 = NowMs(); old->resent = 0; }
    PkRec* r = PkNew();
    r->id = g_pk_next++; if (g_pk_next < 0x8000) g_pk_next = 0x8000;
    r->node = node; r->type = R32(node + 0x10); r->live = true; r->t0 = 0; r->announced = false;   // announced by the pump once the drop code has launched it (velocity known)
    net::PickEv& e = r->ev;
    e = net::PickEv(); e.cmd = 1; e.id = r->id; e.recycled = recycled; e.type = r->type;
    std::memcpy(e.rot, mat, 36); std::memcpy(e.wpos, mat + 9, 12);
    uint32_t b3 = a3, b4 = a4; std::memcpy(&e.a3, &b3, 4); std::memcpy(&e.a4, &b4, 4); e.a5 = a5;
    e.e0 = RF(node + 0xE0); e.e1 = RF(node + 0xE4);
    e.rank = uint8_t(R32(node + 0xE8) & 0xFF); e.suit = uint8_t((R32(node + 0xE8) >> 8) & 0xFF);
    g_pk_spawns++;
    LOGR("pickups: SPAWN id %u type %u at %.1f %.1f %.1f (arg %.1f %.1f %.1f) amount %.1f/%.1f card %u/%u recycled %u (#%u)", e.id, e.type, double(e.wpos[0]), double(e.wpos[1]), double(e.wpos[2]), double(p3[0]), double(p3[1]), double(p3[2]), double(e.e0), double(e.e1), e.rank, e.suit, recycled, g_pk_spawns);
}

// the drop code launches the fresh node (thiscall(node, vec*), ret 4): the host records the vector so every screen throws it the same way
X86_EXTERN_FUNC(__imp__sub_00150BB0);
X86_FUNC(sub_00150BB0) {
    if (!ctx.ecx && net::PickTestSpawn() != 2) {   // the spawn above returned no node (no pool, or a client's suppressed local spawn): the native code would read [0+0x10]
        static int n = 0;
        if (n++ < 20) LOGR("pickups: launch of a null node (caller %08X): skipped, crash avoided", R32(ctx.esp));
        ctx.esp += 8;   // thiscall, ret 4
        return;
    }
    if (net::PickHost()) {
        PkRec* r = PkByNode(ctx.ecx);
        uint32_t v = R32(ctx.esp + 4);
        if (r && !r->announced && InGuest(v)) { for (int i = 0; i < 3; i++) r->ev.vel[i] = RF(v + 4 * uint32_t(i)); r->ev.hasvel = 1; }
    }
    __imp__sub_00150BB0(ctx, base);
    if (net::PickHost() && PkByNode(ctx.ecx)) { static int dn = 0; if (dn++ < 6) DumpNode("after launch", ctx.ecx); }
}

// Kill drop (sub_00138E20, thiscall, no stack args, returns al): the host rolls it natively (-> SpawnPickup above), clients skip it. Power ups OFF = the
// pickup system is never built (devswitch nopowerups), the pool is empty and the spawn would dereference null (Deck crash 11/29 14:35): skipped everywhere.
X86_EXTERN_FUNC(__imp__sub_00138E20);
X86_FUNC(sub_00138E20) {
    if (net::Enabled()) {
        if (net::PickupsOff() || net::PickClient()) {
            static int n = 0;
            if (n++ < 40) LOGR("kill drop: skipped (%s) #%d", net::PickClient() ? "the host owns drops" : "power ups off", n);
            ctx.eax = 0;
            ctx.esp += 4;
            return;
        }
        int slot = -1; net::PickRole(ctx.ecx, &slot);
        static uint32_t lastdrop[16] = {};
        if (slot >= 0 && slot < net::MaxSlots() && slot < 16) {   // one drop per death: the respawn lockout is 3 s, so a second call inside 2.5 s is the same death (native + the host's kill event)
            uint32_t now = NowMs();
            if (lastdrop[slot] && now - lastdrop[slot] < 2500) { ctx.eax = 0; ctx.esp += 4; return; }
            lastdrop[slot] = now;
        }
        LOGR("kill drop: host rolls a drop for slot %d", slot);
    }
    __imp__sub_00138E20(ctx, base);
}

// FindNear (thiscall, ret 4; the per-frame take test of every controller)
X86_EXTERN_FUNC(__imp__sub_00091350);
X86_FUNC(sub_00091350) {
    if (!net::PickHost() && !net::PickClient()) { __imp__sub_00091350(ctx, base); return; }
    uint32_t ctrl = ctx.ecx; int slot = -1;
    int role = net::PickRole(ctrl, &slot);
    { static int dn = 0; static uint32_t lastc[8] = {}; bool seen = false; for (auto c : lastc) if (c == ctrl) seen = true; if (!seen && dn < 8) { lastc[dn++] = ctrl; LOGR("pickups: FindNear first call from ctrl %08X (slot %d, role %d, caller %08X)", ctrl, slot, role, R32(ctx.esp)); } }
    if (role == 2 || slot < 0) { ctx.eax = 0; ctx.esp += 8; return; }   // slot < 0 = an extra actor (4..7): no pickups for it yet (native FindNear reads a human-only field = null deref)
    if (role == 0) {
        __imp__sub_00091350(ctx, base);
        if (InGuest(ctx.eax)) PkTaken(ctx.eax, slot, true);
        return;
    }
    uint32_t now = NowMs();
    if (g_pk_grant_ms && now - g_pk_grant_ms < 3000) {   // the host confirmed a take for this player: run the native take (effect on the real controller)
        g_pk_grant_ms = 0;
        __imp__sub_00091350(ctx, base);
        if (InGuest(ctx.eax)) { PkRec* r = PkByNode(ctx.eax); if (r) r->live = false; LOGR("pickups: granted take applied (type %u)", R32(ctx.eax + 0x10)); }
        return;
    }
    // ask: scan the lists read-only for a node in reach and request it (the host answers TAKEN)
    float rad = RF(ctx.esp + 4);
    if (!std::isfinite(rad) || rad < 0.f || rad > 10.f) rad = 1.5f;
    float reach = RF(0x409470) + rad; reach *= reach;
    const float* m = static_cast<const float*>(HostPtr(ctrl + 0x28));
    float px = m[9], py = m[10], pz = m[11];
    auto near = [&](uint32_t n) { float dx = px - RF(n + 0x3C), dy = py - RF(n + 0x40), dz = pz - RF(n + 0x44); return dx * dx + dy * dy + dz * dz < reach; };
    uint32_t cand = 0; int id = -1;
    uint32_t sb = R32(kPkStatic), sn = R32(kPkStaticN);
    if (InGuest(sb) && sn < 4000) for (uint32_t i = 0; i < sn && !cand; i++) { uint32_t n = sb + i * 0x170; if (R32(n + 0xC) & 0xFF && near(n)) { cand = n; id = int(i); } }
    int g = 0;
    for (uint32_t c = R32(kPkActive); c && !cand && g < 200; c = R32(c + 0x170), g++)
        if ((R32(c + 0xC) & 0xFF) && R32(c + 0x10) != 0xF && near(c)) { PkRec* r = PkByNode(c); if (r) { cand = c; id = r->id; } }
    if (cand && (R32(ctrl + 0x1A8) == 0 || RF(ctrl + 0x1A8) <= 0.f)) {
        uint32_t& last = g_pk_req_ms[(uint32_t(id) & 4095) / 64];
        if (now - last > 300) {
            last = now;
            net::PickEv e; e.cmd = 2; e.id = uint16_t(id); e.type = R32(cand + 0x10);
            net::PickSend(e, 2);
            LOGR("pickups: asked the host to take id %d type %u", id, e.type);
        }
    }
    ctx.eax = 0; ctx.esp += 8;
}



// The poker deck + hands (sub_00162F60, run by sub_0014E700 during every level load) are only built when the profile's Power ups index asks for them AT THAT MOMENT,
// which is before the devswitch answer that sets the index: poker with no deck = SpawnPickup dereferences null (found on the rig 11/29). Set the index first.
X86_EXTERN_FUNC(__imp__sub_0014E700);
X86_FUNC(sub_0014E700) {
    net::PowerUpsIndexEarly();
    __imp__sub_0014E700(ctx, base);
}


// Dead Eye online: native Showdown Dead Eye is an instant lock-on with NO time slowdown, so online no PC ever changes the global
// time scale (0x406528): both setters are skipped (the meter, marks, tints and the auto-fired shots stay native and local; the hits go through normal hit sync).
// ini deadeye_native=1 lets the native slow-mo through (diagnostic only: logs what the game asks for).
// the engine's respawn service (thiscall, every step of a Showdown match) and its spawn point pick (cdecl: index, vec3* home, float* heading)
X86_EXTERN_FUNC(__imp__sub_0006D000);
X86_FUNC(sub_0006D000) {
    net::RespawnOwnership(ctx.ecx);
    __imp__sub_0006D000(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_00137680);
X86_FUNC(sub_00137680) {
    uint32_t home = R32(ctx.esp + 8), head = R32(ctx.esp + 12);
    __imp__sub_00137680(ctx, base);
    if (net::Enabled() && home >= 0x80000000u && home < 0x87FFF000u && head == home + 0xC) net::SpawnOverride(home - 0x5A0, home);
}
// the engine's kill credit (thiscall controller, arg = the victim's actor): noted, so a kill the game credited itself is not credited a second time
// Gun::PullTrigger (thiscall gun, FireParams*; ret 4; al = a shot is due): a bot copy's own AI does not pull it online, the host's shot count does
X86_EXTERN_FUNC(__imp__sub_0015CF70);
X86_FUNC(sub_0015CF70) {
    if (net::Enabled() && net::GunPullBlocked(ctx.ecx, R32(ctx.esp + 4))) { ctx.eax &= ~0xFFu; ctx.esp += 8; return; }
    __imp__sub_0015CF70(ctx, base);
}
// Gun::Discharge (thiscall gun, no arguments): one shot leaves a gun: the host counts its bots' shots here, a client its copies'
X86_EXTERN_FUNC(__imp__sub_0015C890);
X86_FUNC(sub_0015C890) {
    if (net::Enabled()) net::GunDischarge(ctx.ecx);
    __imp__sub_0015C890(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_00138850);
X86_FUNC(sub_00138850) {
    if (net::Enabled()) net::KillCreditNative(ctx.ecx, R32(ctx.esp + 4));
    __imp__sub_00138850(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_000566B0);
X86_FUNC(sub_000566B0) {
    static int n = 0;
    if (n++ < 12) LOGR("dead eye: time scale request %.3f (ra %08X) %s", double(G<float>(ctx.esp + 4)), R32(ctx.esp), net::DeadEyeSlowAllowed() ? "applied" : "ignored online");
    if (!net::DeadEyeSlowAllowed()) { ctx.esp += 4; return; }
    __imp__sub_000566B0(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_000566D0);
X86_FUNC(sub_000566D0) {
    static int n = 0;
    if (n++ < 12) LOGR("dead eye: time scale reset (ra %08X) %s", R32(ctx.esp), net::DeadEyeSlowAllowed() ? "applied" : "ignored online");
    if (!net::DeadEyeSlowAllowed()) { ctx.esp += 4; return; }
    __imp__sub_000566D0(ctx, base);
}

// Poker resolver (sub_0013A220, thiscall): when a hand is full the game scores every hand, pays the pot and then WIPES every card pickup in the active list on THIS PC only.
// Online the pickups are host-owned, so nobody may wipe them locally: the wipe (sub_00150B50 = Deactivate) is skipped while the resolver runs. The pot payout
// itself is the native one on each PC (cosmetic money; the match is kills / time).
static uint32_t g_pok_seq = 0, g_pok_round = 0, g_pok_win = 0, g_pok_last_ms = 0, g_pok_applied_seq = 0;
static net::PokerState g_pok_sent; static bool g_pok_have_sent = false;
static bool PokerOn() {
    if (!net::PickHost() && !net::PickClient()) return false;
    uint32_t prof = R32(0x6585C0); return prof >= 0x10000u && prof < 0x8000000u && R32(prof + 0x20) == 2;
}
static int HandOfCtrl(uint32_t c) { if (!c) return -1; for (uint32_t i = 0; i < 4; i++) if (R32(0x677308 + i * 0x10) == c && InGuest(R32(0x677300 + i * 0x10))) return int(i); return -1; }
static uint32_t PokHash(const net::PokerState& st) {
    uint32_t h = 2166136261u; auto m = [&](uint32_t v) { h ^= v; h *= 16777619u; };
    m(st.ncomm); m(st.hmask); for (int k = 0; k < st.ncomm; k++) { m(uint8_t(st.comm[k][0])); m(uint8_t(st.comm[k][1])); }
    for (int s = 0; s < 8; s++) if (st.hmask & (1u << s)) for (int k = 0; k < 2; k++) { m(uint8_t(st.hole[s][k][0])); m(uint8_t(st.hole[s][k][1])); }
    return h;
}
static void PokerBuild(net::PokerState& st) {
    st = net::PokerState{}; st.lvl = R32(0x65AA0C); st.pot = RF(0x6766D8); st.round = g_pok_round; st.winmask = uint8_t(g_pok_win);
    uint32_t sh = R32(0x677240);
    if (InGuest(sh)) for (uint32_t k = 0; k < 5; k++) { int8_t r = int8_t(R32(sh + 4 + k * 8)), su = int8_t(R32(sh + 8 + k * 8)); if (r != -1 && st.ncomm < 5) { st.comm[st.ncomm][0] = r; st.comm[st.ncomm][1] = su; st.ncomm++; } }
    for (int s = 0; s < 8; s++) {
        int i = HandOfCtrl(net::PokerCtrlOfSlot(s)); if (i < 0) continue;
        uint32_t h = R32(0x677300 + uint32_t(i) * 0x10);
        for (uint32_t k = 0; k < 2; k++) { st.hole[s][k][0] = int8_t(R32(h + 4 + k * 8)); st.hole[s][k][1] = int8_t(R32(h + 8 + k * 8)); }
        st.hmask |= uint8_t(1u << s);
    }
}
static void PokerApply(const net::PokerState& st) {
    uint32_t sh = R32(0x677240);
    if (InGuest(sh)) { for (uint32_t k = 0; k < 5; k++) { W32(sh + 4 + k * 8, k < st.ncomm ? uint32_t(int32_t(st.comm[k][0])) : 0xFFFFFFFFu); W32(sh + 8 + k * 8, k < st.ncomm ? uint32_t(int32_t(st.comm[k][1])) : 0xFFFFFFFFu); } W32(sh + 0x40, st.ncomm % 5u); }
    for (int s = 0; s < 8; s++) {
        if (!(st.hmask & (1u << s))) continue;
        int i = HandOfCtrl(net::PokerCtrlOfSlot(s)); if (i < 0) continue;
        uint32_t h = R32(0x677300 + uint32_t(i) * 0x10);
        for (uint32_t k = 0; k < 2; k++) { W32(h + 4 + k * 8, uint32_t(int32_t(st.hole[s][k][0]))); W32(h + 8 + k * 8, uint32_t(int32_t(st.hole[s][k][1]))); }
        W32(h + 0x40, 2);
    }
    WF(0x6766D8, st.pot);
}
static void PokerPump(X86Context& ctx, bool host) {
    if (!PokerOn()) return;
    uint32_t now = NowMs();
    if (host) {
        net::PokerState st; PokerBuild(st);
        bool chg = !g_pok_have_sent || st.ncomm != g_pok_sent.ncomm || st.hmask != g_pok_sent.hmask || st.round != g_pok_sent.round || st.pot != g_pok_sent.pot
                   || std::memcmp(st.comm, g_pok_sent.comm, sizeof(st.comm)) != 0 || std::memcmp(st.hole, g_pok_sent.hole, sizeof(st.hole)) != 0;
        if (chg) { st.seq = ++g_pok_seq; g_pok_sent = st; g_pok_have_sent = true; g_pok_last_ms = now; net::PokerSend(st, 3); LOGR("poker: state seq %u round %u board %u cards hole mask %02X pot %.0f hash %08X", st.seq, st.round, st.ncomm, st.hmask, double(st.pot), PokHash(st)); }
        else if (now - g_pok_last_ms > 1000) { g_pok_last_ms = now; net::PokerSend(g_pok_sent, 1); }
    } else {
        net::PokerState st;
        while (net::PokerPop(&st)) {
            if (st.lvl != R32(0x65AA0C)) continue;
            PokerApply(st);
            if (st.seq != g_pok_applied_seq) { g_pok_applied_seq = st.seq; LOGR("poker: applied host state seq %u round %u board %u cards hole mask %02X pot %.0f hash %08X", st.seq, st.round, st.ncomm, st.hmask, double(st.pot), PokHash(st)); }
        }
    }
    (void)ctx;
}
static bool g_in_resolver = false;
static uint32_t g_payees[8]; static int g_npayees = 0;   // who the native resolver paid (AddMoney vtable +0x16C runs on each winner while it is resolving)
static void NotePayee(uint32_t actor) { if (g_in_resolver && g_npayees < 8) g_payees[g_npayees++] = actor; }
X86_EXTERN_FUNC(__imp__sub_00138C50);
X86_FUNC(sub_00138C50) { NotePayee(ctx.ecx); __imp__sub_00138C50(ctx, base); }
X86_EXTERN_FUNC(__imp__sub_0013E2F0);
X86_FUNC(sub_0013E2F0) { NotePayee(ctx.ecx); __imp__sub_0013E2F0(ctx, base); }
static void DumpHands(const char* tag) {   // [MEASURE] singleton 0x677240 = the board, 0x677300+i*0x10 {+0 hand, +8 owner} = hole cards; hand = {+4+k*8 (rank,suit), +0x40 write idx}
    char b[600]; int o = 0;
    auto hand = [&](uint32_t h) { o += std::snprintf(b + o, sizeof(b) - size_t(o), "{"); if (InGuest(h)) for (uint32_t k = 0; k < 5; k++) o += std::snprintf(b + o, sizeof(b) - size_t(o), "%d/%d ", int8_t(R32(h + 4 + k * 8)), int8_t(R32(h + 8 + k * 8))); o += std::snprintf(b + o, sizeof(b) - size_t(o), "w%u} ", InGuest(h) ? R32(h + 0x40) : 99u); };
    o += std::snprintf(b + o, sizeof(b) - size_t(o), "single %08X ", R32(0x677240)); hand(R32(0x677240));
    for (uint32_t i = 0; i < 4; i++) { uint32_t h = R32(0x677300 + i * 0x10), ow = R32(0x677308 + i * 0x10); o += std::snprintf(b + o, sizeof(b) - size_t(o), "p%u %08X own %08X ", i, h, ow); hand(h); }
    LOGR("poker: hands %s: pot %.0f players %u %s", tag, double(RF(0x6766D8)), R32(0x652E54), b);
}
X86_EXTERN_FUNC(__imp__sub_0013A220);
X86_FUNC(sub_0013A220) {
    bool on = net::PickHost() || net::PickClient();
    if (on && net::PickClient()) { static int n = 0; if (n++ < 20) LOGR("poker: native resolver skipped (the host resolves and streams the result)"); ctx.esp += 4; return; }
    if (on) { g_in_resolver = true; g_npayees = 0; DumpHands("before"); }
    float pot = RF(0x6766D8);
    __imp__sub_0013A220(ctx, base);
    if (on) {
        g_pok_round++; g_pok_win = 0;
        for (int s = 0; s < 8; s++) { uint32_t c = net::PokerCtrlOfSlot(s); for (int k = 0; k < g_npayees; k++) if (c && g_payees[k] == c) g_pok_win |= 1u << s; }
        LOGR("poker: round %u resolved: winners slot mask %02X (%d paid) pot %.0f", g_pok_round, g_pok_win, g_npayees, double(pot));
        DumpHands("after");
    }
    g_in_resolver = false;
}
X86_EXTERN_FUNC(__imp__sub_00150B50);
X86_FUNC(sub_00150B50) {
    if (g_in_resolver) {
        uint32_t t = R32(ctx.ecx + 0x10);
        if (t >= 0xB && t <= 0xF) { ctx.eax = 0; ctx.esp += 8; return; }
    }
    __imp__sub_00150B50(ctx, base);
}

// the game-thread pump (state-machine hook, every frame): apply host events / answer client requests, re-announce for lost datagrams
void PickPump(X86Context& ctx, bool in_game) {
    if (!in_game) {
        if (!g_pk_lastframe_load) { std::memset(g_pk, 0, sizeof(g_pk)); g_pk_n = 0; std::memset(g_pk_static_done, 0, sizeof(g_pk_static_done)); g_pk_grant_ms = 0; g_pk_spawns = g_pk_takes = 0; g_pk_next = 0x8000; }
        g_pk_lastframe_load = true; g_pk_frames = 0;
        { net::PickEv d; while (net::PickPop(&d)) {} }   // events of the old level are void
        net::PokerReset(); g_pok_have_sent = false; g_pok_round = 0; g_pok_win = 0; g_pok_applied_seq = 0;
        return;
    }
    g_pk_lastframe_load = false;
    if (net::PickTestSpawn()) {   // dev test (ini testspawn=1|2): 25 s into play, ask for a pickup of type 0xF and launch it, the two calls a dynamite impact's listener (0x16E890) makes
        static uint32_t t0 = 0; static bool done = false;
        if (!t0) t0 = NowMs();
        uint32_t c = net::PickCtrlOfSlot(net::PickLocalSlot());
        if (!done && NowMs() - t0 > 25000 && InGuest(c)) {
            done = true;
            LOGR("test: pickup spawn type 15 as a dynamite impact does it (pool table %08X, free %08X, active %08X, guard %s)", R32(kPkTable), R32(kPkFreeHead), R32(kPkActive), net::PickTestSpawn() == 2 ? "OFF" : "on");
            const float* m = static_cast<const float*>(HostPtr(c + 0x28));
            float mt[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, m[9], m[10] + 1.f, m[11]};
            uint32_t save = ctx.esp; ctx.esp -= 64; std::memcpy(HostPtr(ctx.esp), mt, 48); uint32_t vec = ctx.esp;
            uint32_t neg1 = 0xBF800000u;
            uint32_t node = CallGuest(ctx, 0x1547B0, {vec, 0xF, neg1, neg1, 0});
            float v3[3] = {0.f, 0.05f, 0.f}; ctx.esp -= 16; std::memcpy(HostPtr(ctx.esp), v3, 12); uint32_t vv = ctx.esp; ctx.ecx = node; CallGuest(ctx, 0x150BB0, {vv});
            ctx.esp = save;
            LOGR("test: pickup spawn returned node %08X, the game goes on", node);
        }
    }
    {   // [MEASURE] C3: are the level's static pickups identical on every PC (id = index)? one hash per level, compared by the suite
        static uint32_t hashed_level = 0; static int lvl_seen = -1;
        if (++g_pk_frames == 240) {
            uint32_t sb = R32(kPkStatic), sn = R32(kPkStaticN), h = 2166136261u;
            if (InGuest(sb) && sn < 4000) for (uint32_t i = 0; i < sn; i++) {
                uint32_t n = sb + i * 0x170, t = R32(n + 0x10);
                int32_t q[3]; for (int k = 0; k < 3; k++) q[k] = int32_t(std::lround(RF(n + 0x3C + 4 * uint32_t(k)) * 100.f));
                uint32_t v[4] = {t, uint32_t(q[0]), uint32_t(q[1]), uint32_t(q[2])};
                for (uint32_t x : v) { h ^= x; h *= 16777619u; }
            }
            LOGR("pickups: statics %u hash %08X", sn, h);
            {   // PLAYERS-RE C1: the level's spawn sets (read-only dump for the 8-player plan)
                uint32_t lvl = R32(0x65AA0C), n = R32(0x675964);
                LOGR("spawn: level id %08X list head %08X, actors %u (array 0x675930), players %u, sharehealth byte %u", lvl, n, R32(0x67592C), R32(0x652E54), R32(0x675950) & 0xFF);
                for (int i = 0; i < 24 && InGuest(n); i++) {
                    uint32_t nx = 0; char b[300]; int o = 0;
                    for (uint32_t k = 0; k < 8; k++) o += std::snprintf(b + o, sizeof(b) - size_t(o), "%08X ", R32(n + 4 * k));
                    LOGR("spawn: node %08X: %s", n, b);
                    uint32_t obj = n;
                    if (R32(obj + 4) == lvl) { LOGR("spawn: THIS LEVEL: sets %u/%u/%u/%u, first points: %.1f %.1f %.1f | %.1f %.1f %.1f", R32(obj + 8), R32(obj + 12), R32(obj + 16), R32(obj + 20), double(RF(obj + 0x18)), double(RF(obj + 0x1C)), double(RF(obj + 0x20)), double(RF(obj + 0x18 + 0x24)), double(RF(obj + 0x1C + 0x24)), double(RF(obj + 0x20 + 0x24))); }
                    nx = R32(n); if (nx == n) break; n = nx;
                }
            }
            (void)hashed_level; (void)lvl_seen;
        }
    }
    bool host = net::PickHost(), client = net::PickClient();
    if (!host && !client) return;
    if (!R32(kPkTable)) return;   // pickup system not built yet
    { static uint32_t lastp = 0xFFFFFFFF; uint32_t prof = R32(0x6585C0); uint32_t idx = (prof >= 0x10000u && prof < 0x8000000u) ? R32(prof + 0x20) : 99; if (idx != lastp) { lastp = idx; LOGR("pickups: profile %08X Power ups index is %u this level (0 off, 1 cards, 2 poker)", prof, idx); } }
    PokerPump(ctx, host);
    net::PickEv e;
    for (int guard = 0; guard < 24 && net::PickPop(&e); guard++) {
        if (host && e.cmd == 2) {   // a client asks to take id
            uint32_t node = 0;
            if (e.id >= 0x8000) { PkRec* r = PkFind(e.id); if (r && r->live && InGuest(r->node) && (R32(r->node + 0xC) & 0xFF) && R32(r->node + 0x10) == r->type) node = r->node; }
            else { uint32_t sb = R32(kPkStatic), sn = R32(kPkStaticN); if (InGuest(sb) && e.id < sn && (R32(sb + e.id * 0x170 + 0xC) & 0xFF)) node = sb + e.id * 0x170u; }
            if (!node) continue;   // already taken / expired: the earlier TAKEN covers the asker
            {   // the asker must really be near it (its last state position, 3 m): a doctored request is dropped
                uint32_t pc = net::PickCtrlOfSlot(e.src);
                if (InGuest(pc)) {
                    const float* m = static_cast<const float*>(HostPtr(pc + 0x28));
                    float dx = m[9] - RF(node + 0x3C), dy = m[10] - RF(node + 0x40), dz = m[11] - RF(node + 0x44);
                    if (dx * dx + dy * dy + dz * dz > 9.f) { static int n = 0; if (n++ < 10) LOGR("pickups: TAKE_REQ id %u from slot %u refused (%.1f m away)", e.id, e.src, double(std::sqrt(dx * dx + dy * dy + dz * dz))); continue; }
                }
            }
            uint32_t idx; bool st = IsStatic(node, &idx);
            uint32_t ntype = R32(node + 0x10), ncard = R32(node + 0xE8);
            PkTaken(node, e.src, true);
            if (PokerOn() && ntype >= 0xB && ntype <= 0xF) {   // a remote player took a card: the host adds it to the board (its own native takes already did) and resolves a full one
                uint32_t sh = R32(0x677240);
                if (InGuest(sh)) {
                    ctx.ecx = sh; CallGuest(ctx, 0x160650, {uint32_t(int32_t(int8_t(ncard & 0xFF))), uint32_t(int32_t(int8_t((ncard >> 8) & 0xFF)))});
                    LOGR("poker: remote take by slot %u added card %d/%d to the board", e.src, int8_t(ncard & 0xFF), int8_t((ncard >> 8) & 0xFF));
                    ctx.ecx = sh; if (CallGuest(ctx, 0x160680, {}) & 0xFF) { ctx.ecx = net::PickCtrlOfSlot(e.src); CallGuest(ctx, 0x13A220, {}); }
                }
            }
            PkRelease(ctx, node, !st);
        } else if (client && e.cmd == 1) {   // host SPAWN
            if (PkFind(e.id)) continue;
            if (e.recycled) { PkRec* o = PkFind(e.recycled); if (o && o->live) { if (InGuest(o->node) && InActiveList(o->node)) PkRelease(ctx, o->node, true); o->live = false; } }
            uint32_t save = ctx.esp;
            ctx.esp -= 64;
            { float mat[12]; std::memcpy(mat, e.rot, 36); std::memcpy(mat + 9, e.wpos, 12); std::memcpy(HostPtr(ctx.esp), mat, 48); }
            uint32_t vec = ctx.esp, b3, b4; std::memcpy(&b3, &e.a3, 4); std::memcpy(&b4, &e.a4, 4);
            g_pk_applying = true;
            uint32_t node = CallGuest(ctx, 0x1547B0, {vec, e.type, b3, b4, e.a5});
            g_pk_applying = false;
            ctx.esp = save;
            PkRec* r = PkNew();
            r->id = e.id; r->type = e.type; r->t0 = NowMs();
            if (InGuest(node)) {
                r->node = node; r->live = true;
                { static int dn = 0; if (dn++ < 6) DumpNode("client applied", node); }
                {   // always launch: an unlaunched node's update corrupts its position (no velocity sent = settle in place)
                    const float zero[3] = {0.f, 0.05f, 0.f};
                    uint32_t sv = ctx.esp; ctx.esp -= 16; std::memcpy(HostPtr(ctx.esp), e.hasvel ? e.vel : zero, 12); uint32_t vv = ctx.esp;
                    ctx.ecx = node; CallGuest(ctx, 0x150BB0, {vv}); ctx.esp = sv;
                }
                { static int dn = 0; if (dn++ < 6) { LOGR("pickups: client got wpos %.2f %.2f %.2f vel %d %.2f %.2f %.2f", double(e.wpos[0]), double(e.wpos[1]), double(e.wpos[2]), e.hasvel, double(e.vel[0]), double(e.vel[1]), double(e.vel[2])); DumpNode("client applied", node); } }
                WF(node + 0xE0, e.e0); WF(node + 0xE4, e.e1);
                if (e.type >= 0xB) { W32(node + 0xE8, (R32(node + 0xE8) & 0xFFFF0000u) | uint32_t(e.rank) | (uint32_t(e.suit) << 8)); }
                g_pk_spawns++;
                LOGR("pickups: applied SPAWN id %u type %u node %08X (#%u)", e.id, e.type, node, g_pk_spawns);
            } else { r->node = 1; LOGR("pickups: SPAWN id %u type %u: native spawn failed", e.id, e.type); }
        } else if (client && e.cmd == 4) {   // host GONE (expired)
            PkRec* r = PkFind(e.id);
            if (r && r->live) { if (InGuest(r->node) && InActiveList(r->node)) PkRelease(ctx, r->node, true); r->live = false; LOGR("pickups: applied GONE id %u", e.id); }
        } else if (client && e.cmd == 3) {   // host TAKEN
            uint32_t node = 0; bool st = e.id < 0x8000;
            PkRec* r = st ? nullptr : PkFind(e.id);
            if (st) { uint32_t sb = R32(kPkStatic), sn = R32(kPkStaticN); if (InGuest(sb) && e.id < sn) { node = sb + e.id * 0x170u; if (g_pk_static_done[e.id / 32] & (1u << (e.id % 32))) continue; g_pk_static_done[e.id / 32] |= 1u << (e.id % 32); } }
            else { if (!r) { r = PkNew(); r->id = e.id; r->node = 1; r->live = false; continue; } if (!r->live) continue; node = r->node; r->live = false; }
            g_pk_takes++;
            LOGR("pickups: applied TAKEN id %u by slot %u (#%u)", e.id, e.slot, g_pk_takes);
            if (e.slot == net::PickLocalSlot() && st == false && InGuest(node) && InActiveList(node)) { g_pk_grant_ms = NowMs(); r->live = true; r->t0 = 0; }   // mine: the native take runs next frame
            else if (InGuest(node) && (st || InActiveList(node))) PkRelease(ctx, node, !st);
        }
    }
    if (host) {   // a remote human died (the host's kill event): its puppet drops like a bot does
        int sl;
        while ((sl = net::PickTakeDrop()) >= 0) {
            uint32_t c = net::PickDropCtrl(sl);
            if (!InGuest(c)) continue;
            ctx.ecx = c;
            CallGuest(ctx, 0x138E20, {});
        }
    }
    if (host && net::PickTestSecs() > 0) {   // suite: a drop under every remote human, so the client-take path (TAKE_REQ -> TAKEN -> native take) runs
        static uint32_t last = 0; uint32_t now = NowMs();
        if (now - last > uint32_t(net::PickTestSecs()) * 1000u) {
            last = now;
            for (int sl = 0; sl < net::MaxSlots(); sl++) {
                uint32_t c = net::PickCtrlOfSlot(sl);
                if (sl == net::PickLocalSlot() || !InGuest(c)) continue;
                const float* m = static_cast<const float*>(HostPtr(c + 0x28));
                float p3[3] = {m[9], m[10], m[11]};
                float mt[12] = {1, 0, 0, 0, 1, 0, 0, 0, 1, p3[0], p3[1], p3[2]};
                uint32_t save = ctx.esp; ctx.esp -= 64; std::memcpy(HostPtr(ctx.esp), mt, 48); uint32_t vec = ctx.esp;
                uint32_t neg1 = 0xBF800000u;
                uint32_t node = CallGuest(ctx, 0x1547B0, {vec, 0xC, neg1, neg1, 0});
                if (InGuest(node)) { float v3[3] = {0.f, 0.05f, 0.f}; ctx.esp -= 16; std::memcpy(HostPtr(ctx.esp), v3, 12); uint32_t vv = ctx.esp; ctx.ecx = node; CallGuest(ctx, 0x150BB0, {vv}); }   // like the kill drop: launch it (an unlaunched node's update corrupts its position)
                ctx.esp = save;
                PkRec* r = InGuest(node) ? PkByNode(node) : nullptr;
                if (r) { LOGR("pickups: pktest dropped id %u under slot %d", r->id, sl); }
            }
        }
    }
    if (host) for (auto& r : g_pk) if (r.node && !r.announced) { r.announced = true; r.t0 = NowMs(); r.resent = 0; net::PickSend(r.ev, 3); }
    if (host) for (auto& r : g_pk) {   // a drop that expired on its own fuse (money 7 s, fuse): tell everyone (clients never expire a node on their own authority)
        if (!r.node || !r.live || !r.announced || r.node == 1) continue;
        if (!InGuest(r.node)) continue;
        if (!(R32(r.node + 0xC) & 0xFF) || R32(r.node + 0x10) != r.type) {
            r.live = false; r.ev.cmd = 4; r.ev.slot = 255; r.t0 = NowMs(); r.resent = 0;
            LOGR("pickups: GONE id %u type %u (expired)", r.ev.id, r.type);
            net::PickSend(r.ev, 3);
        }
    }
    if (host) {   // lost datagrams: repeat each event once more at 0.4 s and 1.2 s
        uint32_t now = NowMs();
        for (auto& r : g_pk) {
            if (!r.node || !r.t0) continue;
            uint32_t age = now - r.t0;
            if ((r.resent == 0 && age > 400) || (r.resent == 1 && age > 1200)) { r.resent++; net::PickSend(r.ev, 1); if (r.resent == 2 && r.live) { static int dn = 0; if (dn++ < 6) DumpNode("host settled", r.node); } }
        }
    }
    if (host) {   // anti-entropy: one entry per 120 ms is repeated forever (a ~10 s cycle): a client that froze, reconnected or lost a burst converges on the host's set
        static uint32_t last = 0, cur = 0; uint32_t now = NowMs();
        if (now - last > 120) {
            last = now;
            for (int k = 0; k < 96; k++) {
                PkRec& r = g_pk[(cur++) % 96];
                if (!r.node || r.node == 1 || !r.announced || !r.t0) continue;
                if (!r.live && now - r.t0 > 30000) continue;
                net::PickSend(r.ev, 1);
                break;
            }
        }
    }
    if (client && g_pk_grant_ms && NowMs() - g_pk_grant_ms >= 3000) {   // the player walked away from a node the host gave them: drop it
        g_pk_grant_ms = 0;
        for (auto& r : g_pk) if (r.live && r.t0 == 0 && InGuest(r.node)) { if (InActiveList(r.node)) PkRelease(ctx, r.node, true); r.live = false; }
    }
}

// ---- native HUD leaks  ----
// A: the game's tracked-bar widget (the orange "Player" health bar top right). Online the health display setting picks Ours / Game / Both.
X86_EXTERN_FUNC(__imp__sub_001D8360);
X86_FUNC(sub_001D8360) {   // thiscall(hud, vec2* origin, int viewport), ret 8
    if (net::OwnsMatch()) {
        static bool n = false; if (!n) { n = true; LOGR("hud: native top-right health bars hidden (Health display = Ours)"); }
        ctx.esp += 12;
        return;
    }
    __imp__sub_001D8360(ctx, base);
}

// B: the match-start banner is built by sub_00137500 ("First One to $%d Wins!"); rewrite its text from OUR rules. sub_001DA670 is cdecl, plain ret.
X86_EXTERN_FUNC(__imp__sub_001DA670);
X86_FUNC(sub_001DA670) {
    { static int dn = 0; if (dn++ < 12) LOGR("hud: banner call ra %08X buf %08X own %d gm %u", R32(ctx.esp), R32(ctx.esp + 8), int(net::OwnsMatch()), R32(0x652E30)); }
    if (net::OwnsMatch() && (R32(ctx.esp) == 0x139B15 || R32(ctx.esp) == 0x139B31)) {   // native poker centre banner: suppress, our feed line instead
        auto rs = [&](uint32_t p, char* o) { o[0] = 0; if (p < 0x10000u || p >= 0xFFFF0000u) return; for (int i = 0; i < 63; i++) { o[i] = char(G<uint8_t>(p + uint32_t(i))); o[i + 1] = 0; if (!o[i]) break; } };
        char l1[64], l2[64]; rs(R32(ctx.esp + 8), l1); rs(R32(ctx.esp + 12), l2);
        if (R32(ctx.esp) == 0x139B15 || l1[0]) net::PokerFeed(l1, l2);
        ctx.esp += 4;   // cdecl, plain ret: pop the return address only, the caller cleans the args
        return;
    }
    if (net::OwnsMatch() && R32(ctx.esp) == 0x137634) {
        uint32_t buf = R32(ctx.esp + 8);
        if (buf >= 0x10000u && buf < 0xFFFF0000u) {
            char t[64]; net::FormatRuleBanner(t, sizeof(t));
            for (int i = 0; i < 64; i++) { G<uint8_t>(buf + uint32_t(i)) = uint8_t(t[i]); if (!t[i]) break; }
            static int n = 0; if (n++ < 10) LOGR("hud: match-start banner replaced with '%s'", t);
        }
    }
    __imp__sub_001DA670(ctx, base);
}
