#pragma once
// RDR-Online: UDP netplay. Each instance owns one guest pad port (host 0, client 1); its pad is sent to the peer, and
// the peer port is fed from the network, so both instances run the same split-screen Showdown with both players.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>
#include "core/input.h"

namespace net {
bool RematchPending();
void NoteTeardownEsp(uint32_t esp);   // hang evidence: the guest esp the rematch teardown starts with
bool SoundStopFix();   // pause the voices still playing before the front end closes them (rematch freeze fix; ini soundfix=0 = off)
bool DirectStartPending();
bool TakeDirectStart(uint32_t* mask, uint32_t* bots);   // menu-less Showdown start: the player mask (bit per slot)
void RematchLoading();   // the level load of a rematch begins: dismiss the pre-match pages by pad
bool TakeRematchSession(uint32_t* mask, uint32_t* bots);   // a rematch with a new player set (somebody joined or left since the last START)
bool TakeRematch();   // game thread, state machine step: a host-requested new match is due
bool RematchStillOn();   // game thread, at the front end between two matches: the room that asked for the new match is still open here. false = it was left meanwhile, the level must not be loaded
bool LevelOverride(char* out, size_t cap, char suffix);   // Showdown map chosen in the lobby: "lvl_<arch><n>"
void Init();                          // reads online.txt beside the exe; no file = offline, nothing changes
bool Enabled();
bool CoopKeepOneView();
void CoopProbe();
void CoopSetPuppetName(const char* n);
void CoopPuppetSet(const float m[12]);
void DumpActors();
std::string OwnedWeapons(uint32_t player);
int DevSwitch(const char* name);   // 1/0 = answer the game's dev switch, -1 = leave it to the game
int MaxSlots();   // the room size (net.cpp kMaxSlots): the ONE player-count constant, for code outside net.cpp
int RuleTeams();
const char* CharacterCode(int slot);   // 3-letter code the player in this slot picked for the next match (nullptr = default)
int TakeGiveWeapon();
bool TakeCopyGive(uint32_t* ctrl, int* type);   // G6: a weapon for a copy of a seat 1-4 person (its owner owns it)
void CopyGiveDone(uint32_t ctrl, int type);
bool TakePoseCmd(uint32_t* ecx, uint32_t* fn, int32_t* arg, int* tag);   // v60 point 12: one crouch / stand / roll call for a copy this frame (arg < 0 = no argument)
void PoseDone(int tag, uint32_t eax);
bool TestMount();
bool ProbeActors();
void HookAlive();   // the state-machine hook ran: the game code was linked with our RDR.lib
bool HooksOk();
void ClearTeleports();   // drop queued engine set-positions (level change)
int CoopSkip();
void FlagProbe();   // P10: log changes of the level/global flag tables (coopprobe=1)
bool BotFramePre(uint32_t* mask); void BotFrameDrawn(); void DrawnWatch(); void BotFrameEnd();   // G11 botframe: the copies' moves before the picture (level_pick.cpp CopiesBeforeRender; game thread)
bool TakeTeleport(int port, uint32_t* ctrl, float pos[3]); bool TeleportMove(); void TeleportMoved(bool ok); void SetWatchCtx(void* ctx);   // P7: pending engine set-position for the remote controller of this port   // a weapon type id to give the local player (admin / shop), or -1
uint32_t LocalController();
float DamageScale(uint32_t health, float damage);   // TakeDamage hook: room dmg multiplier for player/bot health objects (1 = untouched)
int TestNoAim();                       // dev ini testnoaim (coop.cpp sub_0025A3E0 guard test)
void LogNativeDie(uint32_t health);   // Die hook: "health: native Die (local|bot N)"
void HitDone();   // TakeHit hook, after the game's TakeHit returned (ends the hit the TakeDamage hook reports)
bool HitDropped(uint32_t victim, uint32_t attacker);   // TakeHit hook: this hit's damage is another PC's to decide (puppet's AI copy: a client's bot copy, the host's replay of a joined player's hit on a bot)
void LogHit(uint32_t victim, uint32_t dmg_bits, uint32_t a2, uint32_t a3, uint32_t a4, uint32_t a5, uint32_t a6, uint32_t a7);
void SetBotMask(uint32_t m, uint32_t pup = 0);   // the slots that are computer players this match
int ExtrasFor(uint32_t mask);
void FillCounts(uint32_t mask, int* bots, int* extras);   // host seat rule (fill empty seats with bots up to Max players)
uint8_t FillByte(uint32_t mask);   // host: set this match's bots/extras for humans in mask, returns the START byte bots | extras << 4
bool BigLocal();                    // my human is in slot >= 4: it plays native record 0, everyone else is a puppet
uint32_t PlanSession(uint32_t mask, uint32_t bots);   // per-PC seat layout (see net.cpp); call before building the session
int RecSlot(int r); int ExtSlot(int j); int RecCount();   // the slot a native record / extra actor plays on this PC   // host: extras needed to seat the human puppets in this START mask; returns the effective count
uint32_t CoopPlayer();
bool Actors9();                      // dev actors9=1 (R9.6 probe): the actor table holds 9 (sharehealth byte moved to the host: coop.cpp ShareHealth* hooks)
unsigned ShareRule(); bool ShareHooksRan(); bool ShareHooksMissing();   // coop.cpp: the ShareHealth hooks ran in a level init / were wanted and missing                // actors9: the room's share health rule as the host keeps it
bool TakeProbeMove(uint32_t* ctrl, float p[3]); uint32_t ProbeMoved(uint32_t ctrl, bool ok); void ProbeDown(uint32_t hc);   // R9.6 probes srvpark / testgoto (state hook)
uint32_t CoopExtraActor(int j);      // actor of extra j (slot 4 + j) made by the second factory pass, 0 = none
int ExtraAI();                      // ini extras=N: computer actors beyond the 4 native players
bool CoopWanted();                    // online.txt coop=1
void FilterPad(int port, input::Pad& p);  // from input::Poll, every guest pad read
// the mouse and gyro online (mouse.cpp): they turn the local player's own view by an angle, as in single player
bool MouseLook();                         // false only in the dev control run (mouselook=0)
bool LookHeld();                          // the view keeps still: chat, our menu, a dedicated server
int LookPort();                           // the port whose view the mouse and gyro turn: my own seat's
void SentTurn(float x);                   // this update's yaw, for the right stick in the sent pad
void OwnBearing(float bearing, float full);   // my follow camera's bearing this frame, and its turn for a full stick
bool CopyBearing(int port, float* bearing);   // the bearing of another player's camera, from its owner
bool TurnLog();                           // dev turnlog=1
void DrawOverlay();
void OnPlayerLook(uint32_t player);
float TakeOwnDamage(uint32_t player, uint32_t* health);   // look hook: damage queued for my player (hit reports, admin kill) -> caller runs the native TakeDamage
void OnPage(uint32_t page);                // every active menu page each frame (menu_cursor.cpp): page identification for the map pick
bool AdminCheat(uint32_t player, uint32_t bit);
// admin cheats (net.cpp end): bits 5 no clip, 6 one-hit kills, 7 speed x2, 8 super jump, 9 freeze; cmd 5 bring / host go-to
void AdminBotAction(int target, int cmd);
extern std::atomic<int> g_bring_pending; extern float g_bring_pos[3];
void CheatPad(input::Pad& p);
bool ExitAnyMode();                                  // dev autotest only
bool OfflineCheatsHook();                             // playtest cheats: single player, no room, the CHEATS screen was used
void CheatsStep();                                   // state machine hook, in a level
bool TakeCheatTp(int i, uint32_t* ctrl, float pos[3]);   // i 0..7 bot slots, 8 = my player
bool TakeBotKill(uint32_t* health);
float TakeBotHit(uint32_t* health);   // host: damage a joined player asked to take off a bot (0 = none); the state hook runs the native TakeDamage
uint32_t CheatHit(uint32_t attacker, uint32_t dmg_bits);   // TakeHit hook: damage after one-hit / freeze
void AdminTeleport(int target, bool bring);
void AutoTestHold(uint16_t btn, int16_t ly, uint32_t ms);
void LogLocalPos(const char* why);  // host admin powers, from the game's cheat getter (hud.cpp)
void AdjustViewport(uint32_t viewport);  // each viewport projection: online, own view full screen  // game thread, each player controller each frame (mouse.cpp hook)                   // ImGui status line, each frame
}  // namespace net

// match authority: the framework owns the match rules while a session runs a Showdown match
namespace net {
// drop-in content tables (content.cpp): kind 0 characters, 1 maps, 2 weapons
void ContentLoad();
int ContentCount(int kind);
const char* ContentId(int kind, int i);
const char* ContentName(int kind, int i);
int ContentFind(int kind, const char* id);
// the owner of a bot / puppet decides when and where its copies come back (hooks on the engine's respawn service and spawn point pick)
void RespawnOwnership(uint32_t service);
void SpawnOverride(uint32_t ctrl, uint32_t home);
bool DeadEyeSlowAllowed();
// a kill the host credited to my player goes to the engine's own kill credit (fills the Dead Eye meter); game thread only
void KillCreditNative(uint32_t ctrl, uint32_t victim);
bool TakeKillCredit(uint32_t* ctrl, uint32_t* victim);
void KillCreditDone();
int DeadEyeTestStep();
uint32_t PokerTestStep();
// host on this PC (hostlocal.cpp): the game's own small relay, UPnP/NAT-PMP, join codes
bool LocalRelayStart();
void LocalRelayStop();
bool LocalRelayRunning();
int LocalRelayPort();
int LocalRelayHumans();
void LocalRelaySetRules(const std::string& rules, const std::string& meta);
void NatOpen(int port);
void NatClose();
std::string NatStatus();
std::string JoinCode(int port);
void NatSetPublicAddr(const std::string& ipv4);   // the address the player typed (he opened the router port by hand), checked there; "" = none
bool JoinCodeHasPublic();                         // false while JoinCode only works at home (no router port, no typed address)
std::string JoinCodeForAddr(const std::string& addr);   // a relay server's address as a join code
bool DecodeJoinCode(const std::string& code, std::vector<std::string>& out);
std::string LocalLanIp();
bool OwnsMatch();
bool LeavingArena();   // session gone, arena still up (a leave in progress)
void PokerFeed(const char* l1, const char* l2);   // native poker hand banner -> our feed line
void FormatRuleBanner(char* buf, int n);   // match-start banner text from the host's rules (<= 63 chars)
bool PickupsOff();                    // room rule powerups=0: the kill drop is skipped (the pickup pool is never built)
void DropSeed(uint32_t ctrl, uint32_t* old_seed);   // kill drop: seed the game's rand identically on every screen (slot + drop count)
struct PickEv { uint8_t cmd = 0, slot = 0, src = 0, rank = 0, suit = 0, hasvel = 0; uint16_t id = 0, recycled = 0; uint32_t type = 0; float pos[3] = {}, a3 = -1.f, a4 = -1.f; uint32_t a5 = 0; float e0 = 0, e1 = 0, vel[3] = {}, wpos[3] = {}, rot[9] = {}; };
bool PickHost();                      // host with Power ups on: it owns every drop / pickup
bool PickClient();                    // client with Power ups on: native spawns are suppressed, the host's events are applied
int PickLocalSlot();
void PowerUpsIndexEarly();            // write the room's Power ups index into the profile before the poker init of a level load
void NoteMatchHumans(int n);          // humans (not bots) in the match being built
int MatchHumans();
int PickTakeDrop();                   // host: next remote human slot that died (needs a kill drop), or -1
int PickTestSpawn();                  // ini testspawn=1|2 (dev): one pickup spawn as a dynamite impact makes it; 2 = with the null-pool guards off
int PickTestSecs();                   // ini pktest=N (suite)
uint32_t PickCtrlOfSlot(int slot);
uint32_t PickDropCtrl(int slot);
// a bot's shots are its owner's (hooks on Gun::PullTrigger sub_0015CF70 and Gun::Discharge sub_0015C890; the state hook pulls a copy's trigger)
void HitKind(int kind);   // the TakeHit that starts now is an explosion's blast (1) / a burn (2)
int TestBlast();
void GunDischarge(uint32_t gun);
bool GunPullBlocked(uint32_t gun, uint32_t params);
bool TakeBotShot(int* from, uint32_t* ctrl, uint32_t* gun, uint8_t* params, float* aim, uint32_t* victim);
void BotShotBegin();
void BotShotEnd();
int PickRole(uint32_t ctrl, int* slot);   // 0 native take, 1 local player of a client (asks the host), 2 suppressed
bool PickPop(PickEv* e);              // next host event / client request (game thread)
void PickSend(const PickEv& e, int reps);
struct PokerState { uint32_t seq = 0, lvl = 0, round = 0; uint8_t ncomm = 0, hmask = 0, winmask = 0; int8_t comm[5][2] = {}; int8_t hole[8][2][2] = {}; float pot = 0; };   // host-owned poker (RDK1)
uint32_t PokerCtrlOfSlot(int slot);
bool PokerPop(PokerState* st);          // client: newest host state, if a new one arrived
void PokerReset();
void PokerSend(const PokerState& st, int reps);   // host
void NativeEndBlocked();
int TakeExitToMenu();                 // 1 = leave the arena now (the game's own quit request)
void GameStep(bool frontend, bool loading);
// the game thread did real work without a state step (a map load locks a surface for every texture). The freeze guard takes the newer of "stepped" and this,
// so a long load on a slow PC is not ended as a frozen game; a thread that neither steps nor works is still ended after 45 s, and no load may take over 3 minutes.
void GameThreadProgress();
}  // namespace net

// playtest dev tools (devtools.cpp; ini devtools=1): F3 rewind 5 s, F4 save a waypoint. Offline and single player too.
namespace devtools {
void Enable(bool on);
bool On();
void OnPlayerLook(uint32_t player);
void OnLevelLoad();
bool TakeTeleport(uint32_t* ctrl, float pos[3], float* heading);
void Press(int key);   // 3 = F3, 4 = F4 (test hook)
bool Message(uint32_t msg, uintptr_t wp, intptr_t lp);
void Draw();
}  // namespace devtools
