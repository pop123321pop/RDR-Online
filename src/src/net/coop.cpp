#include <cstdio>
// RDR-Online: campaign co-op experiment. The front end fills the Session (player entries of 0x150 bytes from +0, the player count at
// +0x554) and CommitSession copies it to the globals the level load reads. A story start commits one player; with coop=1 in online.txt
// this hook adds a second human player entry (a copy of the first) before the commit, to see what the story level makes of it.
#include <string>
#include <vector>
#include <cstdint>
#include <cstring>

#include "core/log.h"
#include "net/net.h"
#include "xdk/hle.h"

using namespace kernel;

namespace {
uint32_t g_extra_first = 0, g_extra_made = 0;   // actor index of the first extra actor and how many pass 2 made (0 = none this level)
constexpr hle::Va kSession = SYM(Session);
constexpr hle::Va kGameMode = SYM(GameMode);
constexpr uint32_t kEntrySize = 0x150;
constexpr uint32_t kPlayers = 0x554;
constexpr uint32_t kMapPlayers = 0x558;
uint32_t g_c0 = 0, g_c1 = 0, g_clone = 0;
// R9.6 probe actors9 (dev): the room rule "sharehealth" lived in the byte right after the 8-entry actor table (0x675950 = table index 8). With actors9=1
// it lives here and the five engine sites that touch that byte (config [[hook]] ShareHealth*) use this instead, so index 8 is a free actor slot.
// actors9=0 (default): every hook returns false and the game's own instruction runs on its own byte, exactly as before.
uint8_t g_share = 0;
bool g_share_hooked = false;   // ShareHealthStore ran in this level's init: the hooks are in this PC's game code (its compiler config names them)
}  // namespace

// the build reuses generated code (no recompile), so its hook_exports.h does not name these yet: exported here for the DLL the PC builds
#pragma comment(linker, "/EXPORT:?ShareHealthStore@@YA_NAEAUX86Context@@PEAE@Z")
#pragma comment(linker, "/EXPORT:?ShareHealthTest@@YA_NAEAUX86Context@@PEAE@Z")
// level init 0x62BA9 `mov [0x675950],al` (the rule, before the player factory) / reset 0x136A22 `mov [0x675950],al` (al = 0): kept here instead
bool g_share_hook_seen = false, g_share_missing = false;   // the hook ran at all (its code is compiled in) / a level wanted 9 actors and it had not
bool ShareHealthStore(X86Context& ctx, uint8_t*) {
    g_share_hook_seen = true;
    if (!net::Actors9()) return false;
    g_share = uint8_t(ctx.eax & 0xFF); g_share_hooked = true;
    static int n = 0; if (n++ < 8) LOGR("actors9: share health rule %u kept by the host (byte 0x675950 is actor slot 8 now)", unsigned(g_share));
    return true;
}
// TakeHit 0x13951F / 0x1395BD / 0x139620's 0x13962D `mov cl,[0x675950]`: cl = the host's copy, the game's own `test cl,cl; je` runs next
bool ShareHealthTest(X86Context& ctx, uint8_t*) {
    if (!net::Actors9()) return false;
    ctx.ecx = (ctx.ecx & ~0xFFu) | g_share;
    return true;
}
namespace net { unsigned ShareRule() { return g_share; } bool ShareHooksRan() { return g_share_hook_seen; } bool ShareHooksMissing() { return g_share_missing; } }

X86_EXTERN_FUNC(__imp__sub_CommitSession);
X86_FUNC(sub_CommitSession) {
    if (net::Enabled()) {
        uint32_t players = R32(kSession + kPlayers);
        LOGR("coop: CommitSession GameMode=%u players=%u map=%u entry0 human=%u char='%s' entry1 human=%u", R32(kGameMode), players,
             R32(kSession + kMapPlayers), unsigned(G<uint8_t>(kSession)), reinterpret_cast<const char*>(HostPtr(kSession + 1)),
             unsigned(G<uint8_t>(kSession + kEntrySize)));
        if (net::CoopWanted() && R32(kGameMode) == 0 && players == 1) {
            std::memcpy(HostPtr(kSession + kEntrySize), HostPtr(kSession), kEntrySize);
            G<uint8_t>(kSession + kEntrySize) = 1;
            W32(kSession + kPlayers, 2);
            W32(kSession + kMapPlayers, net::CoopKeepOneView() ? 1 : 2);  // the view layout (0x136AE0) switches on this: 2 = two views
            LOGR("coop: story start with a second human player entry (copied from player 1)");
        }
    }
    if (net::Enabled() && R32(kGameMode) == 1) {   // a Showdown match: swap in the map the host picked (session +0x540 = "lvl_<name><2|4>")
        char* nm = reinterpret_cast<char*>(HostPtr(kSession + 0x540));
        size_t L = std::strlen(nm);
        char nn[24];
        if (L > 4 && std::strncmp(nm, "lvl_", 4) == 0 && net::LevelOverride(nn, sizeof(nn), nm[L - 1])) {
            LOGR("level: session said '%s', host's pick makes it '%s'", nm, nn);
            std::strcpy(nm, nn);
        }
    }
    if (net::Enabled() && R32(kGameMode) == 1) LOGR("level: before commit CurrentLevel='%s'", reinterpret_cast<const char*>(HostPtr(0x652E70)));
    __imp__sub_CommitSession(ctx, base);
    if (net::Enabled() && R32(kGameMode) == 1) {
        char* cl = reinterpret_cast<char*>(HostPtr(0x652E70));
        const char* sn = reinterpret_cast<const char*>(HostPtr(kSession + 0x540));   // the session keeps the m2/m4 suffix (the front end's CurrentLevel is 'lvl_front')
        char sfx = std::strlen(sn) > 4 ? sn[std::strlen(sn) - 1] : '2';
        size_t L = std::strlen(cl);
        char nn[24];
        LOGR("level: after commit CurrentLevel='%s'", cl);
        if (L > 4 && std::strncmp(cl, "lvl_", 4) == 0 && (sfx == '2' || sfx == '4') && net::LevelOverride(nn, sizeof(nn), sfx)) { LOGR("level: CurrentLevel '%s' -> '%s'", cl, nn); std::strcpy(cl, nn); }
    }
    if (net::Enabled()) {
        // the committed per-player records the player factory (0x138090) walks: 0x5C bytes each from 0x653338, +0 = player slot (< 0 = skipped),
        // +0x4C = 1 for an AI actor else a human controller
        for (int i = 0; i < 2; i++) {
            uint32_t r = 0x653338 + i * 0x5C;
            LOGR("coop: record %d: slot %d  ai %u  +4 %08X %08X %08X  +18 %02X  +50 %08X  name '%s'", i, int32_t(R32(r)), R32(r + 0x4C), R32(r + 4), R32(r + 8),
                 R32(r + 12), unsigned(G<uint8_t>(r + 0x18)), R32(r + 0x50), reinterpret_cast<const char*>(HostPtr(r + 0x36)));
        }
        if (net::CoopWanted() && R32(kGameMode) == 0 && R32(0x652E54) == 2) {
            W32(0x653338 + 0x5C, 1);
            LOGR("coop: record 1 set to slot 1 (human controller on pad port 1)");
        }
    }
}

// The player factory (0x138090) makes ONE actor in a story (GameMode 0; up to 4 in a multiplayer mode, but that branch also skips the story
// setup the controller needs, e.g. +0x9F8). For campaign co-op it runs twice in story mode: record 0 as usual, then record 1 swapped into
// record 0's place with the output arrays advanced, restoring the Player globals the first controller set.
static uint32_t GuestNew(X86Context& ctx, uint8_t* base, uint32_t size);
X86_EXTERN_FUNC(__imp__sub_00138090);
X86_FUNC(sub_00138090) {
    if (net::CoopWanted() && R32(kGameMode) == 0 && R32(0x652E54) == 2) {
        const uint32_t kRec = 0x653338, kRecSize = 0x5C;
        uint32_t ret = R32(ctx.esp), a1 = R32(ctx.esp + 4), a2 = R32(ctx.esp + 8);
        LOGR("coop: player factory, first controller (args %08X %08X) rec0+50=%08X rec1+50=%08X rec0+54=%08X rec1+54=%08X", a1, a2, R32(kRec + 0x50), R32(kRec + kRecSize + 0x50), R32(kRec + 0x54), R32(kRec + kRecSize + 0x54));
        __imp__sub_00138090(ctx, base);
        uint32_t player = R32(0x652E38), p4c = R32(0x652E4C), p28 = R32(0x652E28);
        uint8_t rec0[0x5C];
        std::memcpy(rec0, HostPtr(kRec), kRecSize);
        W32(kRec + kRecSize + 0x54, 1);  // pad port 1
        std::memcpy(HostPtr(kRec), HostPtr(kRec + kRecSize), kRecSize);
        ctx.esp -= 4;
        W32(ctx.esp, ret);
        W32(ctx.esp + 4, a1 + 4);
        W32(ctx.esp + 8, a2 + 4);
        LOGR("coop: player factory, second controller");
        __imp__sub_00138090(ctx, base);
        std::memcpy(HostPtr(kRec), rec0, kRecSize);
        W32(0x652E38, player);
        W32(0x652E4C, p4c);
        W32(0x652E28, p28);
        g_c0 = R32(a1); g_c1 = R32(a1 + 4); g_clone = 0;
        LOGR("coop: controllers %08X %08X", R32(a1), R32(a1 + 4));
        for (int i = 0; i < 2; i++) {
            uint32_t ct = R32(a1 + 4 * i);
            if (ct) LOGR("coop: ctrl%d %08X +88C=%08X +890=%08X +894=%08X +9F8=%08X +4=%08X", i, ct, R32(ct + 0x88C), R32(ct + 0x890), R32(ct + 0x894), R32(ct + 0x9F8), R32(ct + 4));
        }
        if (net::CoopKeepOneView()) { W32(0x652E54, 1); LOGR("coop: player count set back to 1 (one view, second actor lives in the world)"); }
        return;
    }
    g_extra_made = 0;
    if (net::ExtraAI() > 0 && R32(kGameMode) == 1 && R32(0x652E54) <= 4) {
        const uint32_t kRec = 0x653338, kRecSize = 0x5C, kBlk = 0x652EE8, kBlkSize = 0x114;
        uint32_t ret = R32(ctx.esp), a1 = R32(ctx.esp + 4), a2 = R32(ctx.esp + 8);
        uint32_t n0 = R32(0x652E54), act0 = R32(0x67592C);
        __imp__sub_00138090(ctx, base);
        uint32_t actN = R32(0x67592C);
        const uint32_t kTable = net::Actors9() ? 9u : 8u;   // actor table entries: 8 (the engine's), 9 with actors9 (index 8 = the old sharehealth byte, moved)
        uint32_t k = std::min<uint32_t>(uint32_t(net::ExtraAI()), 4u), room = actN < kTable ? kTable - actN : 0;   // (a 5th extra comes from a third call below)
        if (k > room) k = room;
        LOGR("extras: pass 1 done: actors %u -> %u, players %u, records %u, sharehealth %u; making %u extra(s)", act0, actN, n0, R32(0x652E20), unsigned(G<uint8_t>(0x675950)), k);
        g_extra_made = 0;
        if (k == 0) return;
        uint8_t srec[4 * 0x5C], sblk[4 * 0x114];
        std::memcpy(srec, HostPtr(kRec), sizeof srec);
        std::memcpy(sblk, HostPtr(kBlk), sizeof sblk);
        uint32_t g38 = R32(0x652E38), g4c = R32(0x652E4C), g28 = R32(0x652E28), g20 = R32(0x652E20), g54 = R32(0x652E54);
        static const char* kXC[4] = {"msrd", "mctn", "msrd", "mctn"};
        for (uint32_t j = 0; j < 4; j++) {
            uint32_t r = kRec + j * kRecSize;
            if (j < k) {
                std::memcpy(HostPtr(r), srec + 0 * kRecSize, kRecSize);
                {   // team / pool index. FFA = 4 pools x 2. Team match: the extra sits on its SEAT's side (even seats RED = native team 0, odd seats BLUE = 1),
                    // like the four native records; it used to get pools 2 / 3 for seats 7 / 8, which the engine treats as two more teams that fight everybody (V15-9)
                    int sl = net::ExtSlot(int(j)); if (sl < 0) sl = 4 + int(j);
                    W32(r, net::RuleTeams() == 2 ? uint32_t(sl & 1) : (j + 4) % 4);
                    if (net::RuleTeams() == 2) LOGR("extras: seat %d on native team %d (team match)", sl + 1, sl & 1);
                }
                std::memset(HostPtr(r + 4), 0, 0x14);
                {   // the character the player in that seat picked (a human in seats 5-8 always showed up as the stock extra before)
                    int sl = net::ExtSlot(int(j)); const char* pc = sl >= 0 ? net::CharacterCode(sl) : nullptr; char cb[8];
                    if (pc) { cb[0] = 'm'; std::memcpy(cb + 1, pc, 3); cb[4] = 0; LOGR("extras: seat %d plays %s (the player's pick)", sl + 1, cb); }
                    std::strcpy(static_cast<char*>(HostPtr(r + 4)), pc ? cb : kXC[j]);
                }
                G<uint8_t>(r + 0x18) = 0; G<uint8_t>(r + 0x22) = 0;
                std::memset(HostPtr(r + 0x36), 0, 0x14);
                std::strcpy(static_cast<char*>(HostPtr(r + 0x36)), "defaultbot");
                W32(r + 0x4C, 1);
                W32(r + 0x50, 4 + j);
                W32(r + 0x54, 0);
                std::memcpy(HostPtr(kBlk + j * kBlkSize), sblk, kBlkSize);   // weapon table of player 1
                W32(kBlk + j * kBlkSize + 0x0C, 0);                          // money 0
            } else {
                W32(r, 0xFFFFFFFFu);
            }
        }
        uint32_t a1x = GuestNew(ctx, base, 64), a2x = GuestNew(ctx, base, 64);
        std::memset(HostPtr(a1x), 0, 64); std::memset(HostPtr(a2x), 0, 64);
        ctx.esp -= 4; W32(ctx.esp, ret); W32(ctx.esp + 4, a1x); W32(ctx.esp + 8, a2x);
        __imp__sub_00138090(ctx, base);
        if (net::ExtraAI() >= 5 && !g_share_hooked) g_share_missing = true;   // the server caps its seats to 7 from the next match (online_menu.inc DedicatedClamp)
        if (net::ExtraAI() >= 5 && !g_share_hooked) LOGR("actors: table holds 8: NO 9th actor, the ShareHealth hooks are not in this PC's game code (its compiler config does not name them): seat %d gets no body", net::ExtSlot(4) + 1);
        if (net::ExtraAI() >= 5 && g_share_hooked && k == 4 && R32(0x67592C) == 8) {   // (a dedicated server: the house + 8 fighters): the 5th extra (the factory walks 4 records: a third call with record 0 alone)
            uint32_t r = kRec;
            int sl = net::ExtSlot(4);
            W32(r, net::RuleTeams() == 2 ? uint32_t(sl & 1) : 3u);   // team match: its seat's side (4 against 4); FFA: pool 3 (pools hold 3/2/2/2 with the house in pool 0, codes stay distinct, <= 4)
            std::memset(HostPtr(r + 4), 0, 0x14);
            { const char* pc = sl >= 0 ? net::CharacterCode(sl) : nullptr; char cb[8]; if (pc) { cb[0] = 'm'; std::memcpy(cb + 1, pc, 3); cb[4] = 0; } std::strcpy(static_cast<char*>(HostPtr(r + 4)), pc ? cb : kXC[0]); }
            W32(r + 0x50, 8);
            for (uint32_t j = 1; j < 4; j++) W32(kRec + j * kRecSize, 0xFFFFFFFFu);
            std::memcpy(HostPtr(kBlk), sblk, kBlkSize); W32(kBlk + 0x0C, 0);
            uint32_t a1y = GuestNew(ctx, base, 64), a2y = GuestNew(ctx, base, 64);
            std::memset(HostPtr(a1y), 0, 64); std::memset(HostPtr(a2y), 0, 64);
            ctx.esp -= 4; W32(ctx.esp, ret); W32(ctx.esp + 4, a1y); W32(ctx.esp + 8, a2y);
            __imp__sub_00138090(ctx, base);
            uint32_t a8 = R32(0x67592C) > 8 ? R32(0x675930 + 4 * 8) : 0;
            LOGR("actors: table holds 9 (sharehealth moved to the host, rule %u): actor 8 = %08X team code %u plays seat %d", net::ShareRule(), a8, a8 ? R32(a8 + 0x94) : 0u, sl + 1);
        }
        if (R32(0x67592C) > kTable) LOGR("error: actors %u over the table's %u entries (index 9 = 0x675954 is the scratch of 0x137C90)", R32(0x67592C), kTable);
        g_extra_first = actN; g_extra_made = R32(0x67592C) > actN ? R32(0x67592C) - actN : 0;
        for (uint32_t i = actN; i < R32(0x67592C) && i < kTable; i++) {
            uint32_t a = R32(0x675930 + 4 * i);
            if (!a) continue;
            uint32_t blk = GuestNew(ctx, base, kBlkSize);
            std::memcpy(HostPtr(blk), HostPtr(R32(a + 0x5D8)), kBlkSize);
            W32(a + 0x5D8, blk);
        }
        std::memcpy(HostPtr(kRec), srec, sizeof srec);
        std::memcpy(HostPtr(kBlk), sblk, sizeof sblk);
        W32(0x652E38, g38); W32(0x652E4C, g4c); W32(0x652E28, g28); W32(0x652E20, g20); W32(0x652E54, g54);
        if (!g_share_hooked) G<uint8_t>(0x675950) = 0;   // (with the hooks that byte is actor 8's pointer; the rule is the host's g_share)   // (actors9: that byte is actor 8's pointer now; the rule is the host's g_share)
        LOGR("extras: pass 2 done: actors %u, players %u, sharehealth %u", R32(0x67592C), R32(0x652E54), net::Actors9() ? net::ShareRule() : unsigned(G<uint8_t>(0x675950)));
        for (uint32_t i = 0; i < R32(0x67592C) && i < kTable; i++) {
            uint32_t a = R32(0x675930 + 4 * i);
            if (a) { uint32_t vt = R32(a); uint32_t f = R32(vt + 0x94); ctx.ecx = a; uint32_t sv = ctx.esp; uint32_t r = CallGuest(ctx, f, {}); ctx.esp = sv; LOGR("extras: actor %u vtable %08X +0x94 -> %08X returns %08X", i, vt, f, r); }
            LOGR("extras: actor %u = %08X team code %u blk %08X stats(+354) %08X +358 %08X", i, a, a ? R32(a + 0x94) : 0u, a ? R32(a + 0x5D8) : 0u, a ? R32(a + 0x354) : 0u, a ? R32(a + 0x358) : 0u);
        }
        return;
    }
    __imp__sub_00138090(ctx, base);
}

// The players init (0x136AE0, cdecl(controllers)) gives every human controller among the first [0x652E54] an input context
// (SetInputContext 0x147650), whose lack crashed the second controller (+0x88C = null) in the one-view co-op mode: the factory sets the
// count back to 1 so the other consumers see one view. For this routine only, the count is 2 again.
X86_EXTERN_FUNC(__imp__sub_00136AE0);
X86_FUNC(sub_00136AE0) {
    uint32_t ctrls = R32(ctx.esp + 4);
    bool two = net::CoopWanted() && R32(kGameMode) == 0 && R32(0x652E54) == 1 && ctrls && R32(ctrls + 4);
    if (two) {
        W32(0x652E54, 2);
        LOGR("coop: players init with 2 controllers (%08X %08X), human-view count %u", R32(ctrls), R32(ctrls + 4), R32(0x652E20));
    }
    __imp__sub_00136AE0(ctx, base);
    if (two) {
        W32(0x652E54, 1);
        for (int i = 0; i < 2; i++) {
            uint32_t ct = R32(ctrls + 4 * i);
            if (ct) LOGR("coop: after init ctrl%d %08X +88C=%08X", i, ct, R32(ct + 0x88C));
        }
    }
}

namespace {
constexpr uint32_t kViewSize = 0x6000;  // the per-controller view object ([ctrl+0x890]) is > 0x53FC bytes; a shallow clone gives ctrl 2 its own scalars
}  // namespace

X86_EXTERN_FUNC(__imp__sub_0005DCC0);  // operator new(size), cdecl
static uint32_t GuestNew(X86Context& ctx, uint8_t* base, uint32_t size) {
    uint32_t ret = 0x1000;
    ctx.esp -= 4; W32(ctx.esp, size);
    ctx.esp -= 4; W32(ctx.esp, ret);
    __imp__sub_0005DCC0(ctx, base);
    ctx.esp += 4;
    return ctx.eax;
}

// 0x13EB30 (thiscall, no stack args): per-frame controller view/pad-mode update; skipped for the co-op second controller. Also where the
// second controllers view object gets cloned from the first ones once the level has made it (null before).
X86_EXTERN_FUNC(__imp__sub_0013EB30);
X86_FUNC(sub_0013EB30) {
    if (net::CoopWanted() && ctx.ecx && ctx.ecx == g_c1 && ((net::CoopSkip() & 1) || ((net::CoopSkip() & 8) && !R32(ctx.ecx + 0x890)))) {
        if (!g_clone && g_c0 && R32(g_c0 + 0x890)) {
            uint32_t save = ctx.ecx, sesp = ctx.esp;
            uint32_t p = GuestNew(ctx, base, kViewSize);
            ctx.esp = sesp; ctx.ecx = save;
            if (p) {
                std::memcpy(HostPtr(p), HostPtr(R32(g_c0 + 0x890)), kViewSize);
                W32(g_c1 + 0x890, p);
                g_clone = p;
                LOGR("coop: ctrl1 view object cloned from ctrl0 (%08X -> %08X)", R32(g_c0 + 0x890), p);
            }
        }
        ctx.esp += 4;  // pop the return address (plain ret)
        return;
    }
    __imp__sub_0013EB30(ctx, base);
}

// 0x1D48D0 / 0x1D48E0 (thiscall, 2 stack args, forward to [this+0x28]): view-object calls; no-op for the co-op clone / a null view.
X86_EXTERN_FUNC(__imp__sub_001D48D0);
X86_FUNC(sub_001D48D0) {
    if (net::CoopWanted() && (ctx.ecx == 0 || ctx.ecx == g_clone)) { ctx.esp += 12; return; }
    __imp__sub_001D48D0(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_001D48E0);
X86_FUNC(sub_001D48E0) {
    if (net::CoopWanted() && (ctx.ecx == 0 || ctx.ecx == g_clone)) { ctx.esp += 12; return; }
    __imp__sub_001D48E0(ctx, base);
}

// 0x14A0B0 (thiscall, plain ret): the human controller per-frame update (input -> actor, camera). The co-op second controller has no actor and no
// view yet, so skip it until its actor exists (next step).
X86_EXTERN_FUNC(__imp__sub_0014A0B0);
X86_FUNC(sub_0014A0B0) {
    if (net::CoopWanted() && ctx.ecx && ctx.ecx == g_c1 && ((net::CoopSkip() & 2) || ((net::CoopSkip() & 16) && !R32(ctx.ecx + 0x890)))) { ctx.esp += 4; return; }
    __imp__sub_0014A0B0(ctx, base);
}


X86_EXTERN_FUNC(__imp__sub_0013B810);
X86_FUNC(sub_0013B810) {
    if (net::CoopWanted() && ctx.ecx && ctx.ecx == g_c1 && (net::CoopSkip() & 4)) { ctx.esp += 4; return; }
    __imp__sub_0013B810(ctx, base);
}

// Probe: walk the manager actor list ([0x65A998]+0x24 head, actor+0x1B8 next) and log every actor with its position; finds the NPA puppet.
namespace net {
static uint32_t g_pup = 0;
static std::string g_pup_name = "NPA";   // the ped whose model was swapped to the player's (online.txt puppet=NAME)
void CoopSetPuppetName(const char* n) { if (n && *n) g_pup_name = n; }
// finds the remote player puppet: the Brimstone ambient ped "NPA" (made a Red-type actor by tools/coop/add_puppet.py) in the manager actor list
static void FindPuppet() {
    uint32_t mgr = R32(0x65A998);
    g_pup = 0;
    if (mgr < 0x82000000 || mgr >= 0x84000000) return;
    uint32_t a = R32(mgr + 0x24);
    for (int n = 0; a && n < 200; n++) {
        uint32_t nm = R32(a + 4);
        if (((nm >= 0x82000000 && nm < 0x83F00000) || (nm >= 0x3C0000 && nm < 0x660000)) && std::memcmp(HostPtr(nm), g_pup_name.c_str(), g_pup_name.size() + 1) == 0 && R32(a + 0xC)) { g_pup = a; return; }
        a = R32(a + 0x1B8);
    }
}
// debug: every 8 s log all actors of the manager list (name, flags, position): shows bots
void DumpActors() {
    static uint32_t fr = 0, dumps = 0;
    if ((fr++ % 480) != 240 || dumps >= 40) return;
    uint32_t mgr = R32(0x65A998);
    dumps++; (void)mgr;
    int cnt = int(R32(0x67592C));
    for (int n = 0; n < cnt && n < 16; n++) {
        uint32_t a = R32(0x675930 + 4 * n);
        float x = 0, y = 0, z = 0; std::memcpy(&x, HostPtr(a + 0x4C), 4); std::memcpy(&y, HostPtr(a + 0x50), 4); std::memcpy(&z, HostPtr(a + 0x54), 4);
        uint32_t hc = R32(a + 0x18); float hp = 0, hm = 0;
        if (hc >= 0x80000000u && hc < 0x87FFFF00u) { std::memcpy(&hp, HostPtr(hc + 0x10), 4); std::memcpy(&hm, HostPtr(hc + 0x14), 4); }
        LOGR("actors[%d] %08X vt %08X si %08X pos %.1f %.1f %.1f hp %.0f/%.0f", n, a, R32(a), R32(a + 0x5D8), x, y, z, double(hp), double(hm));
    }
    LOGR("actors: %d in list", cnt);
}
// m = the remote player's controller transform (3x4: right, up, forward rows, then position), from its state packets
void CoopPuppetSet(const float m[12]) {
    static uint32_t fr = 0;
    if (!g_pup || (++fr % 360) == 0) FindPuppet();
    static uint32_t lg = 0;
    if ((lg++ % 600) == 0) LOGR("coop puppet: actor %08X remote pos %.2f %.2f %.2f", g_pup, m[9], m[10], m[11]);
    if (!g_pup) return;
    uint32_t parts = R32(g_pup + 0xC); if (parts < 0x80000000u || parts >= 0x87FFF000u) return;
    uint32_t mover = R32(parts + 0x74); if (mover < 0x80000000u || mover >= 0x87FFF000u) return;
    if (!mover) return;
    std::memcpy(HostPtr(g_pup + 0x28), m, 48);  // actor transform: 3 rows + position at +0x4C
    for (uint32_t off : {0x150u, 0x160u, 0x1ECu}) std::memcpy(HostPtr(mover + off), m + 9, 12);
}
void CoopProbe() {
    uint32_t mgr = R32(0x65A998);
    if (!mgr) return;
    uint32_t a = R32(mgr + 0x24);
    int n = 0;
    uint32_t player = CoopPlayer();
    LOGR("coop probe: manager %08X head %08X main player %08X pos %.2f %.2f %.2f", mgr, a, player, G<float>(player + 0x4C), G<float>(player + 0x50), G<float>(player + 0x54));
    uint32_t pup = 0, ref = 0; (void)pup;
    while (a && n < 120) {
        uint32_t parts = R32(a + 0xC), mover = (parts > 0x1000) ? R32(parts + 0x74) : 0;
        if (mover > 0x1000 && G<float>(mover + 0x158) > -50.f && !ref) ref = a;
        char nmbuf[28] = {};
        { uint32_t nm = R32(a + 4); if ((nm >= 0x82000000 && nm < 0x83F00000) || (nm >= 0x3C0000 && nm < 0x660000)) for (int k = 0; k < 24; k++) { char ch = char(G<uint8_t>(nm + k)); if (ch < 32 || ch > 126) break; nmbuf[k] = ch; } }
        if (mover > 0x1000)
            LOGR("coop probe: actor %08X name '%s' vt %08X parts %08X mover %08X pos %.2f %.2f %.2f", a, nmbuf, R32(a), parts, mover, G<float>(mover + 0x150), G<float>(mover + 0x154), G<float>(mover + 0x158));
        else
            LOGR("coop probe: actor %08X vt %08X parts %08X", a, R32(a), parts);
        for (uint32_t o = 0; o < 0x5E8; o += 4) {
            if (std::memcmp(HostPtr(a + o), "NPA", 4) == 0) LOGR("coop probe: ^ NAME NPA inline at +%X", o);
            uint32_t p = R32(a + o);
            if (((p >= 0x82000000 && p < 0x83F00000) || (p >= 0x3C0000 && p < 0x660000)) && std::memcmp(HostPtr(p), "NPA", 4) == 0) { pup = a; LOGR("coop probe: ^ NAME NPA via ptr at +%X", o); }
        }
        a = R32(a + 0x1B8);
        n++;
    }
    static int dumped = 0;
    if (pup && dumped < 1 && ref) {
        uint32_t rp = R32(ref + 0xC), rm = rp ? R32(rp + 0x74) : 0;
        if (rm) {
            dumped++;
            LOGR("coop diff: ref %08X vs puppet %08X", ref, pup);
            for (uint32_t o = 0; o < 0x5E8; o += 4) if (R32(ref + o) != R32(pup + o)) LOGR("coop diff: actor +%03X ref %08X pup %08X", o, R32(ref + o), R32(pup + o));
            uint32_t pp = R32(pup + 0xC), pm = R32(pp + 0x74);
            for (uint32_t o = 0; o < 0x300; o += 4) if (R32(rm + o) != R32(pm + o)) LOGR("coop diff: mover +%03X ref %08X pup %08X", o, R32(rm + o), R32(pm + o));
        }
    }
}
}  // namespace net


// P10 probe: the level (0x67B6F0) and global (0x67B6F4) flag tables: table+0x14 capacity, +0x18 entries of 16 bytes (hash, initial, CURRENT float at +8, checkpoint).
// Logs the entries whose current value changed since the last pass (and the first dump), so a script's objective flags can be watched live.
namespace net {
void FlagProbe() {
    static std::vector<float> last[2];
    static uint32_t tabs[2] = {};
    static uint32_t fr = 0;
    if ((fr++ % 30) != 0) return;   // ~2 Hz
    for (int t = 0; t < 2; t++) {
        uint32_t tab = R32(t == 0 ? 0x67B6F0 : 0x67B6F4);
        if (tab < 0x80000000u || tab >= 0x87FFF000u) continue;
        uint32_t cap = R32(tab + 0x14), ents = R32(tab + 0x18);
        if (cap == 0 || cap > 4096 || ents < 0x80000000u || ents >= 0x87FFF000u - cap * 16) continue;
        if (tabs[t] != tab) { tabs[t] = tab; last[t].assign(cap, -12345.f); LOGR("flags: table %d at %08X capacity %u entries %08X", t, tab, cap, ents); }
        int shown = 0;
        for (uint32_t i = 0; i < cap && i < last[t].size(); i++) {
            uint32_t e = ents + i * 16, hash = R32(e);
            if (!hash) continue;
            float cur = G<float>(e + 8);
            if (cur != last[t][i]) {
                if (shown++ < 40) LOGR("flags: t%d [%u] hash %08X init %.2f cur %.2f", t, i, hash, double(G<float>(e + 4)), double(cur));
                last[t][i] = cur;
            }
        }
    }
}
}  // namespace net

// P3 (R1): the player TakeHit (AI + human controllers; the human one wraps it): log who the arguments point at
X86_EXTERN_FUNC(__imp__sub_001394B0);
X86_FUNC(sub_001394B0) {
    if (net::Enabled() && net::HitDropped(ctx.ecx, R32(ctx.esp + 0x1C))) W32(ctx.esp + 4, 0);   // a hit that is another PC's to decide: a puppet's AI copy, a client's copy of a bot, the host's replay of a joined player's shot on a bot
    if (net::Enabled()) W32(ctx.esp + 4, net::CheatHit(R32(ctx.esp + 0x1C), R32(ctx.esp + 4)));   // admin cheats: one-hit kills, frozen shooters
    bool on = net::Enabled();
    if (on) {   // a hit from the radius query (explosion / fire): its record is on the caller's stack (creature hit callback 0x88050: return 0x891AD / 0x89168 blast or bullet, 0x88603 burn)
        uint32_t ret = R32(ctx.esp), a7 = R32(ctx.esp + 0x1C);
        if (ret == 0x891ADu || ret == 0x89168u || ret == 0x88603u) {
            auto in = [](uint32_t p) { return p >= 0x80000000u && p < 0x87FFF000u; };
            // the record lives on the game's stack (the radius query builds it there): a pointer a little above this call's own stack
            uint32_t info = R32(ctx.esp + 0xBC); bool onstk = info > ctx.esp && info - ctx.esp < 0x4000u && info % 4u == 0;
            uint32_t fl = onstk ? R32(info + 0xC) : 0, src = onstk ? R32(info + 0x18) : 0, own = onstk ? R32(info + 0x1C) : 0;
            bool okinfo = onstk && in(src) && (own == a7 || !a7);
            int kind = ret == 0x88603u ? 2 : (okinfo && (fl & 4)) ? 1 : (okinfo && (fl & 8)) ? 2 : 0;
            if (kind) net::HitKind(kind);
            if (net::TestBlast() && (kind || !okinfo)) { static int n = 0; if (n++ < 120) LOGR("hit: radius record: ret %08X victim %08X attacker %08X info %08X flags %X src %08X owner %08X -> %s", ret, ctx.ecx, a7, info, fl, src, own, kind == 1 ? "explosion" : kind == 2 ? "fire" : "not read"); }
        }
    }
    if (on) net::LogHit(ctx.ecx, R32(ctx.esp + 4), R32(ctx.esp + 8), R32(ctx.esp + 0xC), R32(ctx.esp + 0x10), R32(ctx.esp + 0x14), R32(ctx.esp + 0x18), R32(ctx.esp + 0x1C));
    __imp__sub_001394B0(ctx, base);
    if (on) net::HitDone();   // LogHit opened the hit the TakeDamage hook reports
}

// Health::TakeDamage (thiscall, ecx = health, [esp+4] float damage, ret 0x14): the room's dmg=X scales the damage BEFORE the game subtracts it,
// so a lethal hit still reaches the native Die (0x272050) and the death animation plays (writing hp 0 from our tick froze the local player).
X86_EXTERN_FUNC(__imp__sub_00272090);
X86_FUNC(sub_00272090) {
    if (net::Enabled()) {
        float d; uint32_t raw = R32(ctx.esp + 4); std::memcpy(&d, &raw, 4);
        float k = net::DamageScale(ctx.ecx, d);
        if (k != 1.f) { d *= k; std::memcpy(&raw, &d, 4); W32(ctx.esp + 4, raw); }
    }
    __imp__sub_00272090(ctx, base);
}

// Bot AI state 23 (handler 0x23EEE0, entered by 0x23E890 via the SetState switch at 0x243669): the enter routine stores the
// target matrix at [ai+0x2FC] only if the actor's anim bank has a free kind-8 entry (0x15D4C0 returns -1 otherwise); the
// handler then does call 0x7F700 with ecx = [ai+0x2FC] = 0 -> read guest 0000000C (Deck 11/30 17:56:47: host AND joiner
// crashed together, 8 actors TDM + JIP). The state reset 0x23D5C0 also zeroes it. Null -> mark the state done ([ai+0x10]=1)
// so the AI machine (0x242CE0) picks its next state instead of crashing. Logged once per AI object.
X86_EXTERN_FUNC(__imp__sub_0023EEE0);
X86_FUNC(sub_0023EEE0) {
    if (R32(ctx.ecx + 0x2FC) == 0) {
        static uint32_t s_last = 0;
        if (s_last != ctx.ecx) { s_last = ctx.ecx; LOGR("ai: state 23 with no target matrix (ai %08X actor %08X) -> state done, crash avoided", ctx.ecx, R32(ctx.ecx + 0x18)); }
        *reinterpret_cast<uint8_t*>(HostPtr(ctx.ecx + 0x10)) = 1;
        ctx.esp += 4;   // plain thiscall, no stack args: pop the return address
        return;
    }
    __imp__sub_0023EEE0(ctx, base);
}

// true the first time a guard sees this object (16 remembered, then one line per 600 calls): a guard's log line must never repeat per frame
static bool GuardFirst(uint32_t (&seen)[16], uint32_t& n, uint32_t& calls, uint32_t obj) {
    for (uint32_t i = 0; i < n && i < 16; ++i) if (seen[i] == obj) return (++calls % 600) == 0 && n > 16;
    if (n < 16) { seen[n++] = obj; return true; }
    n = 17; return (++calls % 600) == 0;
}

// sub_0025A3E0 (thiscall, ecx = an actor's aim helper, [esp+4] = target matrix, ret 4), called from the hit / damage reaction (0x26A83A, 0x26AF4E, 0x26BC21,
// 0x26BCEA): it looks up the kind-8 entry of the actor's anim bank ([[ecx]+0x20], 0x15D4C0) and, when there is none or it is switched off, the game's own code
// runs "xor eax, eax; mov edx, [eax+4]" = read guest 00000004 (v26 gate S5, 12/01: a client's game died 0.17 s after a hit on a player's copy; stack 0x26A83F
// 0x15D4B5 0x271D4E). Same root as the state-23 guard above. No entry -> skip the call (the aim target is not set for this reaction), logged once per helper.
X86_EXTERN_FUNC(__imp__sub_0025A3E0);
X86_FUNC(sub_0025A3E0) {
    if (net::Enabled()) {
        auto in = [](uint32_t p) { return p >= 0x80000000u && p < 0x87FFF000u; };
        uint32_t self = ctx.ecx, own = in(self) ? R32(self) : 0, bank = in(own) ? R32(own + 0x20) : 0;
        bool ok = false;
        if (in(bank)) {
            ctx.ecx = bank;
            int32_t idx = int32_t(kernel::CallGuest(ctx, 0x15D4C0, {8, 0}));
            ctx.ecx = self;
            uint32_t on = R32(bank + 8), tab = R32(bank);
            ok = idx >= 0 && idx < 4096 && in(on) && in(tab) && *reinterpret_cast<uint8_t*>(HostPtr(on + uint32_t(idx))) != 0 && in(R32(tab + uint32_t(idx) * 4));
            if (int t = net::TestNoAim(); t && ok) {   // dev (ini testnoaim): 1 = act as if the entry were switched off (the guard's path), 2 = switch it off and run the game's code (the crash, for the record)
                uint8_t* en = reinterpret_cast<uint8_t*>(HostPtr(on + uint32_t(idx)));
                if (t == 2) { *en = 0; LOGR("test: testnoaim=2: kind-8 entry of bank %08X switched off, the game's own code runs", bank); __imp__sub_0025A3E0(ctx, base); return; }
                ok = false;
            }
        }
        if (!ok) {
            static uint32_t s_seen[16], s_n = 0, s_calls = 0;
            if (GuardFirst(s_seen, s_n, s_calls, self)) { LOGR("anim: aim helper %08X has no kind-8 anim entry (bank %08X) -> target not set, crash avoided", self, bank); }
            ctx.esp += 8;   // thiscall with one stack argument: pop the return address and the argument
            return;
        }
    }
    __imp__sub_0025A3E0(ctx, base);
}

// sub_00230D00 (thiscall, ecx = actor part, no stack args) = "mov ecx, [ecx+0x40]; jmp 0x25A1E0": the aim helper's per-frame update (called from 0x8AFB4).
// 0x25A1E0 has the same hole as 0x25A3E0 above: with no lock target ([h+0x20] = 0), no override ([h+0x18] = 0) and the actor's state [S+8] in {0, 2, 4} it looks
// up the kind-8 entry of the anim bank and, when there is none or it is switched off, runs "xor eax, eax; mov edi, [eax+4]" = read guest 00000004 (v28 gate S5,
// 12/01 17:24: the HOST died 7 s after the guard had fired for the same bank; dump RDR.dll+96DEAC = this function, r8 = the bank). on that path do what
// the function does when it has nothing to aim (its tail from 0x25A332: run the hold timer down, clear [h+0x14]) and skip the lookup. Logged once per helper.
X86_EXTERN_FUNC(__imp__sub_00230D00);
X86_FUNC(sub_00230D00) {
    if (net::Enabled()) {
        auto in = [](uint32_t p) { return p >= 0x80000000u && p < 0x87FFF000u; };
        auto rf = [](uint32_t a) { float f; uint32_t r = R32(a); std::memcpy(&f, &r, 4); return f; };
        uint32_t part = ctx.ecx, self = in(part) ? R32(part + 0x40) : 0, own = in(self) ? R32(self) : 0;
        uint32_t act = in(own) ? R32(own + 0x14) : 0, x = in(act) ? R32(act + 0x90) : 0;
        uint32_t st = (in(x) && *reinterpret_cast<uint8_t*>(HostPtr(x + 0x7C)) == 0) ? R32(x + 0x2C) : 0, bank = in(own) ? R32(own + 0x20) : 0;
        if (net::TestNoAim() >= 3) {   // dev: what the update sees (why the lookup is or is not reached)
            static uint32_t s_n = 0, s_seen = 0, s_lines = 0;
            int sv8 = in(st) ? int(R32(st + 8)) : -1;
            if (sv8 != 1 && s_lines < 60 && s_seen != (self ^ uint32_t(sv8 * 7919))) { s_seen = self ^ uint32_t(sv8 * 7919); ++s_lines; LOGR("test: aim update helper %08X in state %d (lock %08X override %08X bank %08X)", self, sv8, in(self) ? R32(self + 0x20) : 0, in(self) ? R32(self + 0x18) : 0, bank); }
            if ((s_n++ % 9000) == 0) LOGR("test: aim update #%u part %08X helper %08X lock %08X override %08X state %d bank %08X", s_n, part, self, in(self) ? R32(self + 0x20) : 0, in(self) ? R32(self + 0x18) : 0, in(st) ? int(R32(st + 8)) : -1, bank);
        }
        const int tna = net::TestNoAim();
        const bool lookup = in(st) && (R32(st + 8) == 0 || R32(st + 8) == 2 || R32(st + 8) == 4);   // the states in which the game looks the entry up
        if (in(st) && in(bank) && R32(self + 0x20) == 0 && R32(self + 0x18) == 0 && (lookup || tna == 3)) {
            ctx.ecx = bank;
            uint32_t sv = ctx.esp;
            int32_t idx = int32_t(kernel::CallGuest(ctx, 0x15D4C0, {8, 0}));
            ctx.esp = sv; ctx.ecx = part;
            uint32_t on = R32(bank + 8), tab = R32(bank);
            bool ok = idx >= 0 && idx < 4096 && in(on) && in(tab) && *reinterpret_cast<uint8_t*>(HostPtr(on + uint32_t(idx))) != 0 && in(R32(tab + uint32_t(idx) * 4)) && in(R32(R32(tab + uint32_t(idx) * 4) + 4));
            if (int t = tna; t && ok) {   // dev (ini testnoaim): 3 = take the guard's path on EVERY update with no lock and no override, in any state (in the other states the game's own code does the same, so play must not change);
                                          // 4 = switch the entry off in a lookup state and run the game's code (the crash, for the record; a plain bot fight never reaches such a state); 5 = only the "test:" lines
                if (t == 4) { *reinterpret_cast<uint8_t*>(HostPtr(on + uint32_t(idx))) = 0; LOGR("test: testnoaim=4: kind-8 entry of bank %08X switched off, the game's own aim update runs", bank); __imp__sub_00230D00(ctx, base); return; }
                if (t == 3) ok = false;
            }
            if (!ok) {
                static uint32_t s_seen[16], s_n = 0, s_calls = 0;
                if (GuardFirst(s_seen, s_n, s_calls, self)) { LOGR("anim: aim update %08X has no kind-8 anim entry (bank %08X, state %u%s) -> nothing aimed this frame, crash avoided", self, bank, R32(st + 8), tna == 3 ? ", forced by testnoaim=3" : ""); }
                *reinterpret_cast<uint8_t*>(HostPtr(st + 0x1D0)) = 0;                 // 0x25A200
                if (uint32_t held = R32(self + 0x1C)) {                               // 0x25A332: the hold timer
                    float t = rf(self + 0x24), zero = rf(0x3C5FF8);
                    if (t > zero) { t -= rf(0x406504); uint32_t r; std::memcpy(&r, &t, 4); W32(self + 0x24, r); }
                    if (t < zero) { if (in(held)) *reinterpret_cast<uint8_t*>(HostPtr(held + 0x15C)) = 0; W32(self + 0x1C, 0); W32(self + 0x24, 0); }
                }
                W32(self + 0x14, 0);                                                  // 0x25A373
                ctx.esp += 4;   // plain thiscall, no stack args: pop the return address
                return;
            }
        }
    }
    __imp__sub_00230D00(ctx, base);
}

// Health::Die (thiscall, ecx = health): log whose death the game itself runs (suite HD: the local player's death must come through here)
X86_EXTERN_FUNC(__imp__sub_00272050);
X86_FUNC(sub_00272050) {
    if (net::Enabled()) net::LogNativeDie(ctx.ecx);
    __imp__sub_00272050(ctx, base);
}

// P8: the dev switch registry: "is <name> set" (cdecl, name at [esp+4], result in al)
X86_EXTERN_FUNC(__imp__sub_000833D0);
X86_FUNC(sub_000833D0) {
    uint32_t p = R32(ctx.esp + 4);
    if (net::Enabled() && p > 0x10000 && p < 0x8000000) {
        int r = net::DevSwitch(reinterpret_cast<const char*>(HostPtr(p)));
        if (r >= 0) { ctx.eax = uint32_t(r); ctx.esp += 4; return; }
    }
    __imp__sub_000833D0(ctx, base);
}

// Level init (0x613A0) builds the per-player stats block: ctor 0x5A150(count) makes `count` entries of 0x4D0 bytes, then a loop (0x63320) hands entry i to
// controller i of the [0x652E54] native players (SetStats 0x1385D0, ret 4). Extra actors (second factory pass) get no entry there, and the stats pointer
// [ctrl+0x354] they read every frame stayed null (crash 11/29 23:50). So the ctor makes room for them and the loop's last call also fills them.
X86_EXTERN_FUNC(__imp__sub_0005A150);
X86_FUNC(sub_0005A150) {
    if (g_extra_made && R32(ctx.esp) == 0x632FE) {
        LOGR("extras: stats block count %u -> %u", R32(ctx.esp + 4), R32(ctx.esp + 4) + g_extra_made);
        W32(ctx.esp + 4, R32(ctx.esp + 4) + g_extra_made);
    }
    __imp__sub_0005A150(ctx, base);
}
X86_EXTERN_FUNC(__imp__sub_001385D0);
X86_FUNC(sub_001385D0) {
    uint32_t ret = R32(ctx.esp), entry = R32(ctx.esp + 4), ctrl = ctx.ecx, n0 = R32(0x652E54);
    __imp__sub_001385D0(ctx, base);
    if (g_extra_made && ret == 0x6332F && n0 && ctrl == R32(0x675930 + 4 * (n0 - 1))) {
        for (uint32_t j = 0; j < g_extra_made; j++) {
            uint32_t a = R32(0x675930 + 4 * (g_extra_first + j));
            if (!a) continue;
            ctx.esp -= 8; W32(ctx.esp, ret); W32(ctx.esp + 4, entry + 0x4D0 * (j + 1));   // ret 4 popped both: push them again
            ctx.ecx = a;
            __imp__sub_001385D0(ctx, base);
            LOGR("extras: stats entry for actor %u = %08X", g_extra_first + j, R32(a + 0x354));
        }
    }
}

namespace net {
// extras (actors made by the second factory pass): the actor of extra j (slot 4 + j), or 0 when this level has none
uint32_t CoopExtraActor(int j) {
    if (j < 0 || uint32_t(j) >= g_extra_made) return 0;
    return kernel::R32(0x675930 + 4 * (g_extra_first + uint32_t(j)));
}
}  // namespace net
