// Who won a match: plain decisions, numbers in and the winner out. No Windows and no game calls in here: tests/test_match_rules.cpp runs it on any PC.
// Results: a seat 0..7 (in a team match any seat stands for its team), -1 = the match goes on, -2 = a draw. Team = seat parity, as TeamOf() in net.cpp.
#pragma once
#include <cstdint>

namespace net {
constexpr int kRuleSeats = 8;   // = kMaxSlots (net.cpp checks it)

// the time limit ran out. seats = the seats that count. In a team match the team totals decide (of all seats: the same totals the MATCH OVER line shows).
inline int TimeLimitWinner(const int* kills, uint32_t seats, bool teams) {
    int team = -1;
    if (teams) {
        int sum[2] = {0, 0};
        for (int i = 0; i < kRuleSeats; i++) sum[i & 1] += kills[i];
        if (sum[0] == sum[1]) return -2;
        team = sum[1] > sum[0] ? 1 : 0;
    }
    int best = team, bk = -1; bool tie = false;   // (team match: seat 0 / 1 stands for its team when no seat of it counts any more)
    for (int i = 0; i < kRuleSeats; i++) {
        if (!((seats >> i) & 1u) || (team >= 0 && (i & 1) != team)) continue;
        if (kills[i] > bk) { bk = kills[i]; best = i; tie = false; }
        else if (kills[i] == bk) tie = true;
    }
    return team < 0 && (tie || best < 0) ? -2 : best;   // (no seat counted: a draw too, -1 would let the match go on with its time over)
}

// last man standing. members = the seats of this match (people + bots, never somebody who waits in the lobby), gone = members who left it.
// It ends when one member at most still has lives.
inline int LastStanding(const int* deaths, uint32_t members, uint32_t gone, int lives) {
    int in = 0, alive = 0, last = -1;
    for (int i = 0; i < kRuleSeats; i++) {
        if (!((members >> i) & 1u)) continue;
        in++;
        if (((gone >> i) & 1u) || deaths[i] >= lives) continue;
        alive++; last = i;
    }
    if (in < 2 || alive > 1) return -1;
    return alive == 1 ? last : -2;
}

// Times are uint32 ms stamps, 0 = never. Another PC sends under my seat. first / last = when its packets began and last came (a break of 3 s starts anew). One stray packet, or a
// few late ones, are no claim: they must keep coming for 3 s.
inline uint32_t ClaimFirst(uint32_t first, uint32_t last, uint32_t now) { return last && int32_t(now - last) < 3000 ? first : now; }
inline bool SeatTaken(uint32_t first, uint32_t last, uint32_t now) { return last && int32_t(now - last) < 3000 && int32_t(last - first) >= 3000; }

// last man standing: does this member count as gone? played = in play since the HOST is in play (a loader heard in the lobby or on the last map is not),
// left = the session marked it silent. Who never got in play has 150 s (a slow laptop loads over 52 s, v49-v54 send no busy word).
inline bool SeatGone(bool played, bool left, uint32_t quiet_ms, uint32_t host_in_play_ms) {
    return quiet_ms > 20000 && (played ? left : host_in_play_ms > 150000);
}
// the host's own line to the relay: since when it stands (0 = away). While it is away everybody is silent, and they come back a little after it: 30 s.
inline uint32_t LineSince(uint32_t since, bool up, uint32_t now) { return !up ? 0u : since ? since : now | 1u; }
inline bool LineSteady(uint32_t since, uint32_t now) { return since && now + 1u - since > 30000u; }   // (unsigned: a server keeps one line for weeks; + 1: the stamp is now | 1)
}  // namespace net
