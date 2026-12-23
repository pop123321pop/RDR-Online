// (v35): the logic of a COPY this PC does not own (a client's copy of the host's bot, a human puppet in seats 5-8). Pure: no game memory, no
// Windows, no globals, so the game (net.cpp) and the Pi-side simulation (tools/rig/puppet_sim.cpp, driven by tools/rig/sim_netcode.py) compile the
// SAME code. Three parts:
//   Interp    the owner's last snapshots, in the OWNER's clock, drawn 100 ms in the past (lerp), carried on at most 150 ms past the newest one
//   Step      one frame of one copy: when to leave it alone (dead, just spawned), when to set it hard (new life, teleport, > 3 m off), else a
//             speed-limited move towards the interpolated point. The result goes through the engine's set-position every frame.
//   LifeStep  the host's alive flag -> at most ONE death of the copy per death on the host; a dead copy is never given health or moved here
#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace puppet {
constexpr int kBuf = 16;
constexpr float kDelayMs = 100.f;     // drawn this far behind the owner
constexpr float kExtrapMs = 150.f;    // carried on at the last speed at most this long past the newest snapshot, then held
constexpr float kSnapM = 3.f;         // further off than this (or a snapshot that jumps this far): one hard set, no walk
constexpr uint32_t kSettleMs = 500;   // a copy that just came alive here is left to the engine's own spawn this long, then set hard once
constexpr uint32_t kHardRetryMs = 250;   // a copy that stays > 3 m off after a hard set (the engine holds it): tried again this often, not every frame
constexpr uint32_t kYieldMs = 500;   // a copy the engine keeps pushing back is left alone this long
constexpr float kMaxStepM = 0.28f;   // one frame's set may always move a copy this far (the 0.3 m smoothness bar at 60 fps) ...
constexpr float kMaxStepSpeed = 11.f;   // ... and on a longer frame as far as this speed covers (m/s; under the 12 m/s jump bar below)
constexpr float kJumpSpeed = 12.f;   // a step over 0.3 m is a jump only when it is also faster than this over its frame
constexpr uint32_t kPlaceMs = 5000;   // the engine places a respawned copy itself within this long (rig 12/05: 1.3-4.5 s)
constexpr uint32_t kQuietMs = 1000;   // the smoothness numbers skip this long after a spawn / death / respawn (suite DS5, check_desync)

struct Snap { uint32_t t; float p[3]; };   // t = the owner's clock, unwrapped from the packet's 16 bits
struct Interp {
    int n = 0;
    uint32_t seq = 0, t_un = 0, off0 = 0, last_arr = 0, resync = 0;
    uint16_t last16 = 0;
    float adj = 0.f;      // smoothed (arrival - owner clock - off0): the link's delay as seen lately; jitter is averaged out (1/16 per packet)
    bool snap = false;    // the buffer started over on a jump (spawn / respawn / teleport): the next set is a hard one
    Snap b[kBuf];
};
inline float Dist(const float* a, const float* b) { float x = a[0] - b[0], y = a[1] - b[1], z = a[2] - b[2]; return std::sqrt(x * x + y * y + z * z); }

// a snapshot from the owner: seq = packet number, t16 = owner's clock (low 16 bits of its ms), arr = this PC's clock at arrival
inline bool Push(Interp& I, uint32_t seq, uint16_t t16, uint32_t arr, const float* p) {
    if (I.n) {
        int32_t ds = int32_t(seq - I.seq);
        if (ds == 0) return false;   // the same packet again (the game looks once a frame)
        uint32_t ga = arr - I.last_arr;
        uint16_t dt16 = uint16_t(t16 - I.last16);
        if (ga > 1000) I.n = 0;   // a long silence: a new time base whatever the numbers say (another host starts its packet numbers over)
        else if (ds < 0 && ds > -1000) return false;   // an older packet
        else if (ds < 0 || dt16 > 2000) I.n = 0;   // the owner started over (no hard set by itself: the 3 m rule decides)
        else if (dt16 == 0) { I.seq = seq; return false; }   // no clock step: not a new sample
        else {
            const Snap& L = I.b[I.n - 1];
            if (Dist(p, L.p) > kSnapM + 0.02f * float(dt16)) { I.n = 0; I.snap = true; }   // faster than 20 m/s over 3 m: a spawn / respawn / teleport
            I.t_un += dt16; I.last16 = t16;
            float e = float(int32_t(arr - I.t_un - I.off0)) - I.adj;
            if (std::fabs(e) > 250.f) { I.off0 = arr - I.t_un; I.adj = 0.f; I.resync++; }   // the link's delay moved a lot (or this PC stalled): new offset at once
            else I.adj += e / 16.f;
            if (I.n == kBuf) { std::memmove(I.b, I.b + 1, sizeof(Snap) * (kBuf - 1)); I.n = kBuf - 1; }
            I.b[I.n].t = I.t_un; std::memcpy(I.b[I.n].p, p, 12); I.n++;
            I.seq = seq; I.last_arr = arr;
            return true;
        }
    }
    I.t_un = t16; I.last16 = t16; I.off0 = arr - I.t_un; I.adj = 0.f;
    I.b[0].t = I.t_un; std::memcpy(I.b[0].p, p, 12); I.n = 1;
    I.seq = seq; I.last_arr = arr;
    return true;
}
// where the copy is drawn at this PC's time `now`; speed = the owner's speed there (m/s)
inline bool At(const Interp& I, uint32_t now, float out[3], float* speed) {
    if (speed) *speed = 0.f;
    if (!I.n) return false;
    const Snap& L = I.b[I.n - 1];
    float x = float(int32_t(now - I.off0 - L.t)) - I.adj - kDelayMs;   // the drawn time, in ms after the newest snapshot (negative = between snapshots)
    std::memcpy(out, L.p, 12);
    if (I.n == 1) return true;
    if (x >= 0.f) {   // past the newest: carry on at the last speed for at most 150 ms, then hold
        const Snap& P = I.b[I.n - 2];
        float dt = float(std::max<uint32_t>(1u, L.t - P.t)), v = Dist(L.p, P.p) / dt;   // m per ms
        if (v < 0.02f) { float a = std::min(x, kExtrapMs); for (int k = 0; k < 3; k++) out[k] += (L.p[k] - P.p[k]) / dt * a; if (speed) *speed = x < kExtrapMs ? v * 1000.f : 0.f; }
        return true;
    }
    for (int i = I.n - 2; i >= 0; i--) {
        float xi = -float(L.t - I.b[i].t);
        if (x >= xi || i == 0) {
            const Snap& A = I.b[i]; const Snap& B = I.b[i + 1];
            float dt = float(std::max<uint32_t>(1u, B.t - A.t)), f = std::max(0.f, std::min(1.f, (x - xi) / dt));
            for (int k = 0; k < 3; k++) out[k] = A.p[k] + (B.p[k] - A.p[k]) * f;
            if (speed) *speed = x >= xi ? Dist(A.p, B.p) / dt * 1000.f : 0.f;
            return true;
        }
    }
    return true;
}

struct Metrics { uint32_t frames = 0, jumps = 0, big = 0, hard = 0, late = 0, place = 0, yield = 0; float worst = 0.f, off = 0.f;
    float big_st = 0.f, big_hd = -1.f, big_out = -1.f; uint32_t big_hms = 0, big_life = 0;
    // hard sets by cause (12/05, DS5): a new life; the owner's snapshot jumped; > 3 m off for the first time; > 3 m off again inside 3 s of this copy's last hard set (it did not hold)
    uint32_t h_new = 0, h_snap = 0, h_far = 0, h_again = 0; int cause = 0; float cause_d = 0.f; uint32_t cause_life = 0, cause_since = 0; };   // late = a hard set the engine only took on a later frame (a spawn hold); big_* = the last step over 0.3 m (for the log)
struct Copy {
    Interp ip;
    uint32_t act = 0, quiet_until = 0, settle_until = 0, last_hard = 0, hard_ms = 0, yield_until = 0; uint8_t refuse = 0;
    float hard_at[3] = {};   // the last hard set's place, until the copy is seen there
    bool was_dead = true, need_hard = false, have_out = false, have_last = false;
    uint32_t prev_fdt = 16;   // the frame before this one took this long (the step seen now was made over it)
    float out[3] = {}, last[3] = {};
};
struct In {
    uint32_t now = 0, fdt = 16;   // this PC's clock, ms since the last frame
    uint32_t act = 0;             // the copy's actor (a new one = a new life)
    bool here_dead = false, owner_alive = true, smooth = true;
    bool have_snap = false; uint32_t seq = 0, arr = 0; uint16_t t16 = 0; float snap_pos[3] = {};   // the owner's newest snapshot
    float cur[3] = {};            // where the copy is now
};
inline bool Later(uint32_t a, uint32_t b) { return int32_t(a - b) > 0; }
// one frame of one copy. true = set[] goes through the engine's set-position now (*hard: a hard set, not a step).
inline bool Step(Copy& C, const In& in, Metrics& M, float set[3], bool* hard) {
    if (hard) *hard = false;
    bool dead = in.here_dead || !in.owner_alive;
    bool fresh = !dead && (C.act != in.act || C.was_dead);   // a new life: a new actor, or back from dead (here or on the owner's PC)
    if (dead || fresh || in.fdt > 250) { uint32_t q = in.now + kQuietMs; if (Later(q, C.quiet_until) || !C.quiet_until) C.quiet_until = q; }
    if (C.have_last && C.act == in.act && !dead && !fresh && !Later(C.quiet_until, in.now)) {   // the numbers: how far this copy moved since the last frame
        float st = Dist(in.cur, C.last);
        M.frames++;
        // the step seen now (where the copy is against where it was a frame ago) was SET in the frame before and shown over that frame's time, so its speed is
        // taken over the longer of the two frame times (rig 12/06, testhitch: a 0.37 m set made for a 61 ms frame was read against the next 16 ms frame = '23 m/s')
        const float mdt = float(std::max<uint32_t>(std::max<uint32_t>(in.fdt, C.prev_fdt), 1u));
        // our own hard set (new life / > 3 m) that the engine took only now (it held a fresh spawn longer than the quiet time): the snap the rules allow, not a jump
        bool late = C.hard_ms && st > 0.3f && uint32_t(in.now - C.hard_ms) < 3000 && Dist(in.cur, C.hard_at) < 0.3f;
        if (late) { M.late++; C.hard_ms = 0; st = 0.f; }
        // the engine's own respawn placement (rig 12/05: 1.3-4.5 s into a new life the engine moves the copy 2-43 m by itself, away from where we set it;
        // the next frame's 3 m rule sets it back): a respawn snap the rules allow, counted on its own, not a jump
        bool place = !late && st > 0.3f && uint32_t(in.now - (C.settle_until - kSettleMs)) < kPlaceMs && C.have_out && Dist(in.cur, C.out) > 0.3f;   // v37: 0.3 m, was 1 m (DS gate 12/05: the engine placed a copy 0.82 m off, 2.9 s into its life)
        if (place) { M.place++; st = 0.f; }
        if (st > 0.3f && st * 1000.f / mdt > kJumpSpeed) { M.big++; M.big_st = st; M.big_hd = C.hard_ms ? Dist(in.cur, C.hard_at) : -1.f; M.big_hms = C.hard_ms ? in.now - C.hard_ms : 0; M.big_life = in.now - (C.settle_until - kSettleMs); M.big_out = C.have_out ? Dist(in.cur, C.out) : -1.f; }
        if (st > 0.15f && st * 1000.f / mdt > 15.f) M.jumps++;
        M.worst = std::max(M.worst, st);
    }
    if (C.hard_ms && (Dist(in.cur, C.hard_at) < 0.3f || uint32_t(in.now - C.hard_ms) >= 3000)) C.hard_ms = 0;   // landed (or given up on)
    C.act = in.act; std::memcpy(C.last, in.cur, 12); C.have_last = true; C.prev_fdt = in.fdt;
    if (dead) { C.ip.n = 0; C.ip.snap = false; C.have_out = false; C.need_hard = false; C.was_dead = true; return false; }   // a corpse is never moved
    if (fresh) { C.was_dead = false; C.settle_until = in.now + kSettleMs; C.need_hard = true; C.have_out = false; C.ip.n = 0; C.ip.snap = false; }
    if (in.fdt > 250) C.have_out = false;   // this PC stalled: where we last put the copy means nothing now
    if (in.have_snap) Push(C.ip, in.seq, in.t16, in.arr, in.snap_pos);
    if (!in.smooth || Later(C.settle_until, in.now)) return false;
    float tg[3], v = 0.f;
    if (!At(C.ip, in.now, tg, &v)) return false;
    float d = Dist(tg, in.cur);
    if (C.need_hard || C.ip.snap || d > kSnapM) {
        if (!C.need_hard && !C.ip.snap && C.last_hard && uint32_t(in.now - C.last_hard) < kHardRetryMs) return false;
        { uint32_t since = C.last_hard ? uint32_t(in.now - C.last_hard) : 0xFFFFFFFFu;
          M.cause = C.need_hard ? 1 : C.ip.snap ? 2 : since < 3000 ? 4 : 3; M.cause_d = d; M.cause_life = in.now - (C.settle_until - kSettleMs); M.cause_since = since;
          (M.cause == 1 ? M.h_new : M.cause == 2 ? M.h_snap : M.cause == 3 ? M.h_far : M.h_again)++; }
        C.need_hard = false; C.ip.snap = false; C.last_hard = in.now ? in.now : 1; M.hard++;
        std::memcpy(C.hard_at, tg, 12); C.hard_ms = in.now ? in.now : 1;
        { uint32_t q = in.now + kQuietMs / 2; if (Later(q, C.quiet_until)) C.quiet_until = q; }
        std::memcpy(C.out, tg, 12); C.have_out = true; std::memcpy(set, tg, 12);
        if (hard) *hard = true;
        return true;
    }
    M.off = std::max(M.off, d);
    // from where WE last put it (the copy's own AI may have walked it a little since: that is thrown away). When the copy is further from that
    // than one frame of its own walking, the engine did not take our last set (or moved it): then from where it really is, so that it walks
    // back instead of jumping when the sets land again (rig run 12/02 21:24: steps of 0.3-0.9 m, each as large as the copy's distance from the host)
    bool ours = C.have_out && Dist(in.cur, C.out) < std::max(0.12f, 0.007f * float(in.fdt));
    // the engine pushing back (rig 12/05 dedicated: a fresh copy set into a spot its physics refused went back and forth 0.42 m a frame, 13 frames): after 3 refused
    // sets in a row it is left alone for kYieldMs (it stays < 3 m off; further = a hard set above)
    if (C.have_out && !ours) { if (++C.refuse >= 3) { C.refuse = 0; C.yield_until = in.now + kYieldMs; M.yield++; } } else C.refuse = 0;
    if (C.yield_until && Later(C.yield_until, in.now)) { C.have_out = false; return false; }
    const float* base = ours ? C.out : in.cur;
    float stp[3] = {tg[0] - base[0], tg[1] - base[1], tg[2] - base[2]}, len = std::sqrt(stp[0] * stp[0] + stp[1] * stp[1] + stp[2] * stp[2]);
    float maxstep = std::max(ours ? 3.f : 8.f, 1.25f * v + 1.f) * float(std::min<uint32_t>(std::max<uint32_t>(in.fdt, 1u), 100u)) / 1000.f;   // catch up, never faster than this (8 m/s when walking back: faster than the copy's own AI walks it away)
    // and never a visible jump in one frame. (v46): the bar is a SPEED, not a length: 0.28 m a frame is 17 m/s at 60 fps but only 4 m/s at 15 fps, slower than
    // a bot runs, so on a slow or uneven PC every running copy fell behind until the 3 m rule set it hard (the stepping of SYNC-AUDIT G11; Pi sim: 15 fps, 30 fps
    // with every third frame +80 ms). A frame may move a copy 0.28 m, or as far as 11 m/s covers in that frame, whichever is more.
    maxstep = std::min(maxstep, std::max(kMaxStepM, kMaxStepSpeed * float(std::min<uint32_t>(std::max<uint32_t>(in.fdt, 1u), 100u)) / 1000.f));
    float k = len > maxstep ? maxstep / len : 1.f;
    float o[3] = {base[0] + stp[0] * k, base[1] + stp[1] * k, base[2] + stp[2] * k};
    std::memcpy(C.out, o, 12); C.have_out = true;
    if (Dist(o, in.cur) < 0.005f) return false;
    std::memcpy(set, o, 12);
    return true;
}

// ---- life and death of a client's copy of a host bot. The host's alive flag is the only thing that kills a copy; one death per death there. ----
struct Life {
    uint32_t alive_act = 0, alive_since = 0, dead_since = 0, ask_ms = 0;
    bool host_was_alive = false, death_done = false;
};
enum class Do { Follow, Corpse, AskKill, WaitHost, Fallback };
// Follow   = alive here and on the host: facing + health are the host's (position is Step's)
// Corpse   = dead here: nothing is written into it (no health, no transform, no set-position)
// AskKill  = the host's bot died, this copy has not died for it yet: run the engine's death on it now
// WaitHost = alive here, dead on the host, and this copy already died once for that death (it respawned first): left alone, NOT killed again
// Fallback = dead here 10 s while the host's lives and no respawn came: the old "follow the host again" (logged; check_desync fails on it)
inline Do LifeStep(Life& L, uint32_t now, uint32_t act, bool here_dead, bool host_alive, bool authority) {
    if (!now) now = 1;
    if (here_dead || L.alive_act != act) { L.alive_since = here_dead ? 0 : now; L.alive_act = here_dead ? 0 : act; }
    else if (!L.alive_since) L.alive_since = now;
    if (host_alive) { L.host_was_alive = true; L.death_done = false; }
    else if (here_dead) L.death_done = true;   // the copy is down for this death of the host's bot
    if (!(here_dead && host_alive)) L.dead_since = 0;
    else if (!L.dead_since) L.dead_since = now;
    else if (now - L.dead_since > 10000) return Do::Fallback;
    if (here_dead) return Do::Corpse;
    if (host_alive) return Do::Follow;
    if (!authority) return Do::WaitHost;
    if (L.death_done) return Do::WaitHost;
    // not in the copy's first 1.5 s alive here (a copy killed inside its own respawn stood up again), and asked at most once a second until it lands
    if (L.alive_since && now - L.alive_since > 1500 && (!L.ask_ms || now - L.ask_ms > 1000)) { L.ask_ms = now; return Do::AskKill; }
    return Do::WaitHost;
}
}  // namespace puppet
