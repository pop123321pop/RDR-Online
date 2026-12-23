// Unit test of src/net/match_rules.h (no game, no Windows):  g++ -std=c++20 -Wall -Wextra -I src tests/test_match_rules.cpp -o /tmp/tmr && /tmp/tmr
// The v55_* functions are copies of the rules as they stood in v55 (net.cpp). Each fault is shown on them first: a check that the old rule passes proves nothing.
#include <cstdio>
#include "net/match_rules.h"

static int fails = 0;
static void Check(const char* what, bool ok, int got, int want) {
    std::printf("%s  %s (got %d, want %d)\n", ok ? "PASS" : "FAIL", what, got, want);
    if (!ok) fails++;
}
static void Is(const char* what, int got, int want) { Check(what, got == want, got, want); }
static void V55Wrong(const char* what, int got, int right) { std::printf("%s  v55 is wrong here: %s (v55 says %d, right is %d)\n", got != right ? "PASS" : "FAIL", what, got, right); if (got == right) fails++; }

static int v55_time(const int* kills, uint32_t seats) {
    int best = -1, bk = -1; bool tie = false;
    for (int i = 0; i < 8; i++) {
        if (!((seats >> i) & 1u)) continue;
        if (kills[i] > bk) { bk = kills[i]; best = i; tie = false; }
        else if (kills[i] == bk) tie = true;
    }
    return tie ? -2 : best;
}
static int v55_lms(const int* deaths, uint32_t heard, int lives) {   // heard = me, everybody a packet came from, bots
    int alive = 0, last = -1, in = 0;
    for (int i = 0; i < 8; i++) {
        if (!((heard >> i) & 1u)) continue;
        in++;
        if (deaths[i] < lives) { alive++; last = i; }
    }
    return in >= 2 && alive <= 1 ? (alive == 1 ? last : -2) : -1;
}

static bool old_gone(bool heard, bool left, uint32_t quiet, uint32_t since) { return heard ? left && quiet > 20000 : since > 150000; }   // the first version of this review: "heard" = in the lobby too

int main() {
    using net::TimeLimitWinner; using net::LastStanding;
    // A4: time limit in a team match (seats 0 2 4 6 = RED, 1 3 5 7 = BLUE)
    { int k[8] = {4, 6, 4, 0}; V55Wrong("A4 RED 8 - BLUE 6, the best player is BLUE", v55_time(k, 0xF), 0); Is("A4 RED 8 - BLUE 6: RED's best seat", TimeLimitWinner(k, 0xF, true), 0); }
    { int k[8] = {5, 3, 5, 3}; V55Wrong("A4 RED 10 - BLUE 6, two RED players level", v55_time(k, 0xF), 0); Is("A4 RED 10 - BLUE 6 is no draw", TimeLimitWinner(k, 0xF, true), 0); }
    { int k[8] = {4, 5, 2, 1}; V55Wrong("A4 6 - 6, one BLUE player best", v55_time(k, 0xF), -2); Is("A4 6 - 6 is a draw", TimeLimitWinner(k, 0xF, true), -2); }
    { int k[8] = {0, 0, 0, 0, 0, 2, 0, 1}; Is("teams on seats 5-8: BLUE's best seat", TimeLimitWinner(k, 0xFF, true), 5); }
    { int k[8] = {9, 3, 0, 2}; Is("teams: the best RED player is no member any more, a RED seat still stands for RED", TimeLimitWinner(k, 0b1110, true), 2); }
    { int k[8] = {9, 3}; Is("teams: no RED seat counts any more, RED still wins", TimeLimitWinner(k, 0b0010, true), 0); }
    { int k[8] = {0, 0}; Is("teams 0 - 0 is a draw", TimeLimitWinner(k, 0b11, true), -2); }
    // free for all keeps the v55 result, for every score 0..2 on four seats
    { int bad = 0; for (int c = 0; c < 81; c++) { int k[8] = {c % 3, c / 3 % 3, c / 9 % 3, c / 27}; for (uint32_t s = 1; s < 16; s++) if (TimeLimitWinner(k, s, false) != v55_time(k, s)) bad++; } Is("free for all: same winner as v55 in 81 x 15 cases, differences", bad, 0); }
    { int k[8] = {}; V55Wrong("A4 free for all, no seat counted: the match never ended", v55_time(k, 0), -2); Is("A4 free for all, no seat counted: a draw", TimeLimitWinner(k, 0, false), -2); }
    // A13 / O5: last man standing
    { int d[8] = {3, 3, 0, 0}; V55Wrong("A13 seats 0 and 1 are out, seat 3 only waits in the lobby", v55_lms(d, 0b1111, 3), 2); Is("A13 a waiter does not count: seat 2 wins", LastStanding(d, 0b0111, 0, 3), 2); }
    { int d[8] = {0, 3, 1}; V55Wrong("A13 seat 1 is out, seat 2 left with lives", v55_lms(d, 0b0111, 3), 0); Is("A13 a leaver is not alive: seat 0 wins", LastStanding(d, 0b0111, 0b0100, 3), 0); }
    { int d[8] = {0, 1}; V55Wrong("O5 two players, the other one leaves", v55_lms(d, 0b0011, 3), 0); Is("O5 two players, one leaves: the other wins", LastStanding(d, 0b0011, 0b0010, 3), 0); }
    { int d[8] = {2, 2, 1}; Is("three players with lives: goes on", LastStanding(d, 0b0111, 0, 3), -1); }
    { int d[8] = {3, 3}; Is("nobody has lives left: a draw", LastStanding(d, 0b0011, 0, 3), -2); }
    { int d[8] = {0}; Is("alone from the start: no winner", LastStanding(d, 0b0001, 0, 3), -1); }
    { int d[8] = {3, 1, 0, 0, 3, 3, 3, 3}; Is("eight seats, 2 and 3 empty: seat 1 is the last one in", LastStanding(d, 0b11110011, 0, 3), 1); }
    // A10: another PC under my seat (packets every 20 ms, one stray packet, late packets of my own old session)
    {
        auto run = [](uint32_t t0, int from, int to, int step, int ask) { uint32_t f = 0, l = 0; for (int t = from; t <= to; t += step) { uint32_t n = (t0 + uint32_t(t)) | 1u; f = net::ClaimFirst(f, l, n); l = n; } return int(net::SeatTaken(f, l, t0 + uint32_t(ask))); };
        Is("A10 nobody else under my seat", int(net::SeatTaken(0, 0, 5000)), 0);
        Is("A10 one stray packet is no claim", run(1000, 0, 0, 20, 10), 0);
        Is("A10 my own late packets, 2 s of them, are no claim", run(1000, 0, 2000, 20, 2010), 0);
        Is("A10 another player for 4 s takes the seat", run(1000, 0, 4000, 20, 4010), 1);
        Is("A10 ... also when the ms clock wraps in between", run(0xFFFFF800u, 0, 4000, 20, 4010), 1);
        Is("A10 ... and not any more 4 s after his last packet", run(1000, 0, 4000, 20, 8000), 0);
        Is("A10 a stray packet every 3.5 s never adds up", run(1000, 0, 35000, 3500, 35010), 0);
    }
    // O5: who counts as gone (old = the first version of this rule)
    { bool o = old_gone(true, true, 25000, 25000); V55Wrong("O5 (first version, not v55) a v49 player heard in the lobby still loads 25 s after the host is in play", o, 0); Is("O5 a loader is not gone after 25 s", net::SeatGone(false, true, 25000, 25000), 0); }
    Is("O5 a loader is not gone after 149 s", net::SeatGone(false, true, 149000, 149000), 0);
    Is("O5 never in play after 151 s: gone", net::SeatGone(false, true, 151000, 151000), 1);
    Is("O5 in the lobby screen, still heard, after 200 s: not gone", net::SeatGone(false, false, 100, 200000), 0);
    Is("O5 played and left: gone after 20 s", net::SeatGone(true, true, 21000, 60000), 1);
    Is("O5 played, silent 15 s: not gone", net::SeatGone(true, true, 15000, 60000), 0);
    Is("O5 a line that stands for 30 days is steady", net::LineSteady(1001, 1000 + 30u * 86400000u), 1); Is("O5 a line that stands since this moment is not", net::LineSteady(1001, 1000), 0);
    {   // the host's line is away from 100 s to 125 s, one look a second: everybody is silent for 25 s and "left"
        uint32_t since = 0; int old_out = 0, out = 0, later = 0;
        for (uint32_t t = 1000; t <= 200000; t += 1000) {
            bool up = t < 100000 || t >= 125000; uint32_t quiet = up && t < 160000 ? (t < 128000 && t >= 125000 ? t - 100000 : 0) : t >= 160000 ? t - 160000 : t - 100000;   // back 3 s after the line; really gone from 160 s
            since = net::LineSince(since, up, t);
            bool left = quiet > 12000, g = net::LineSteady(since, t) && net::SeatGone(true, left, quiet, t);
            if (t < 160000) { old_out |= old_gone(true, left, quiet, t); out |= g; } else later |= g;
        }
        V55Wrong("O5 (first version, not v55) the host's line is away for 25 s: the others are counted out", old_out, 0); Is("O5 the host's line is away: nobody is gone", out, 0); Is("O5 who leaves 35 s after it came back is", later, 1);
    }
    std::printf("%s: %d failed\n", fails ? "FAIL" : "PASS", fails);
    return fails ? 1 : 0;
}
