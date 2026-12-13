// The application protocol. One datagram carries one message.
//
// Every datagram starts with: magic u16, protocol version u8, message type u8.
// Handshake (stateless on the server until the cookie comes back, so a spoofed
// source address cannot take a slot):
//   C->S Hello{nonce}                         S->C Challenge{nonce, cookie, server key}
//   C->S Connect{nonce, cookie, client key}   S->C Welcome{id, token}
// The two keys are X25519 public keys; from Connect on every message is sealed
// (crypto.hpp): Connect's name, Welcome and everything after it.
// Then C->S State at the client's send rate and S->C Snapshot at the server's
// tick rate, both unreliable and sequenced. S->C Reliable carries the few
// ordered events (player joined/left, a hit); the client acks them in State.
// C->S Fire is a shot: the server judges it against where the others were at
// the time the shooter saw them (lag compensation).
// C->S Entities lists what else this client owns in the world (street pedestrians and
// vehicles near a player who is the authority for that street); the server replicates
// them like players.
//
// Protocol 5 adds: health kept by the server (in every snapshot's header; kFlagDead on a
// record), reliable Text and Var events (a line to read; a world variable such as the time
// of day), C->S SetVar from the session's host, a reason in the server's Disconnect, the
// saved place in Welcome, and Entities lists split over several datagrams with one index
// (kParkedK) kept for the car a player left.
//
// Protocol 6 adds what a shared mission needs: the indices from kMissionK0 up are for what a
// mission (a script) of the owner's game made, heard from any player like the parked car;
// kFlagDead on an owned ped; C->S Harm, a viewer's game saying what it did to another
// player's ped, passed on to the owner as a reliable Harm event.
//
// Protocol 7 adds packed ped and vehicle details to State, Entities and Snapshot. Paint,
// body health and broken doors follow the snapshot's description (kFlagMeta). S->C Shots
// carries the visuals of accepted Fire and Projectile messages. C->S Chat asks to broadcast
// a Text line. A Hit gives the damage scored and the victim's life, which changes on respawn.
//
// Protocol 8: Fire says how far the shooter's own game let the bullet go before the world
// stopped it (the server has no map: a wall is only known to a game), and the server judges
// a shot against the victim's posture. A reliable ChatResult answers every Chat.
//
// Protocol 9: the server gives out the ids of what players own (a record's id no longer says
// whose it is: its description does, and the id stays with the thing when its owner changes).
// A car has one id whether it is driven, left parked, driven off by someone else, or kept by
// the server after its owner has gone. The health of a shared ped is the server's. Reliable
// events travel in three lanes (session, combat, chat) that do not wait on each other. A
// mission's state (running, its part and goal, a cutscene, how it ended) is the server's and
// every client is told. Shots carry the weapon; projectiles have their own numbers, a
// velocity and an end. Details carry more of a ped's posture and a vehicle's tilt.
//
// Protocol 12: C->S Ready says what the client's game can do: its build, which of the features
// below its player has switched on, which the game has the natives for, which were lost to a
// fault, and which have been seen to work. Being connected says none of that.
//
// Protocol 13: what must not be lost is answered. A use key press and a projectile's end are
// said until the server's Answer, and the end reaches the others on the reliable combat lane.
// A move to another world is a step both sides take: the snapshot says its number (epoch), a
// client's messages carry the one they are of, and only those of the present one are heard.
// A passenger is told the seat it was given. A refused Connect says why.
//
// Protocol 14: a client says which death it has seen (`heard`), so nobody is brought back before
// it knows; a passenger how many seats the car has in its game; a player on foot which car, and
// which seat, it is getting into. A variable a game signals says whose it is and of which world.
// A vehicle's engine health travels beside its body's.
//
// Protocol 15: the server has no map, the games have. Before a shot or a blast costs a player
// health, it asks the games of others who stand there whether a wall is in the way: S->C Look,
// C->S Saw.
//
// Sealed client messages carry the player's slot in clear after the header, so the
// server finds the session by slot, not by address: a client whose address changes
// (a NAT rebinding, Wi-Fi to mobile) just carries on.
// A datagram of another protocol version is answered with 4 bytes: magic, the
// server's version, kVersionReply. That layout never changes between versions.
#pragma once
#include "crypto.hpp"
#include "types.hpp"
#include "wire.hpp"

#include <algorithm>
#include <string>

namespace mp {

constexpr uint16_t kMagic = 0x504D;
// One number for one wire: what changes a byte of it, or how many things a packet may hold, takes the
// next (test_wire_print fails otherwise). Two builds that say the same number must understand each other.
constexpr uint8_t kProtocol = 20;
constexpr uint8_t kVersionReply = 0x7F;
constexpr size_t kMaxDatagram = 1200; // conservative: fits VPN encapsulation
constexpr size_t kMaxName = 20;
constexpr size_t kMaxPassword = 128;
constexpr size_t kMaxText = 120; // a line of text from the server, or a world variable's value
constexpr size_t kHelloSize = 64; // padded so the Challenge reply is never larger than the request

enum class Msg : uint8_t { Hello = 1, Challenge, Connect, Welcome, State, Snapshot, Reliable, Disconnect, Reject, Fire, Entities, PathCheck, PathReply, SetVar, Harm, Shots, Chat, Projectile, Mission, Use, Ready, Answer, Look, Saw };
constexpr uint8_t kLastMsg = static_cast<uint8_t>(Msg::Saw);
// Hit: `other` shot `player`, whose health is now `value`. Text: a line for the player to read.
// Var: the world variable `name` is now `text` (the time of day, the weather, whatever a script keeps).
// Harm (to the owner only): the ped at the owner's index `player` was hurt in another player's game
// (`value` health, kHarmKill: killed there) and its health, which is the server's, is now `hp`;
// `other` is harm_who(attacker, the owner's gen).
// ChatResult (to the sender only): what became of its Chat number `other` (the low 16 bits): `value` is a ChatEnd,
// `player` how many players were not sent it (their lines were too full). Sent says the server took it, not that it was read.
// ShotEnd: a projectile of `player` (its generation `other`) has ended: `text` is the shot's
// body (put_shot_body), `name` when, as a Hit's. It is on a reliable lane: what is in the air
// is shown from unreliable packets, but that it blew up must not be lost with one.
// Mission: the session's mission as the server has it: `player` whose game runs it (kNoLink: a
// script's), `other` its number, `value` a MissionSt with kMissionCut, `damage` its part,
// `name` its name, `text` what is to be done now, `life` the epoch of the player told (its moves
// between worlds): it is of the world that player is in then, and nothing in any other.
// Mark: a place a server script shows the players (a label, an area to reach or to use):
// `player` its number, `value` a MarkKind (None: it is gone), `other` its world, `name` its
// label, `text` "x y z radius", `hp` which setting of that number this is (a use names it).
// Given (to the owner only): another player took the street car this game lists at index
// `player` (generation `value`): it goes on as that player's car, id `other`, held by slot
// `hp`. The server no longer hears that entry: the game is to let its own copy go (or make it
// the stand-in for id `other`), or there would be two cars.
enum class RelKind : uint8_t { PlayerJoined = 1, PlayerLeft = 2, Hit = 3, Text = 4, Var = 5, Harm = 6, ChatResult = 7, Mission = 8, Mark = 9, Given = 10, ShotEnd = 11 };
constexpr uint8_t kLastRel = static_cast<uint8_t>(RelKind::ShotEnd);
// Point: only shown. Area: a script hears who walks into it. Use: a script hears who presses the use key in it.
enum class MarkKind : uint8_t { None = 0, Point = 1, Area = 2, Use = 3 };
constexpr int kMaxMarks = 64;
// A world variable whose name starts so is a signal: told to who is here now, kept ten
// seconds, never saved and never told to who joins later (a jump to follow, a one-off cue).
inline bool signal_key(std::string_view k) { return k.substr(0, 3) == "ev."; }
// Why a ped another game owns lost health in this one (HarmMsg): only what the reporting player did is heard.
enum class Cause : uint8_t { Unknown = 0, Bullet = 1, Blast = 2, Vehicle = 3, Melee = 4 };
// Reliable events travel in lanes, each with its own numbering and acknowledgment, so a burst
// in one (chat) never holds up another (a hit, a join).
enum : int { kLaneSession = 0, kLaneCombat = 1, kLaneChat = 2, kLanes = 3 };
inline int lane_of(RelKind k) {
    return k == RelKind::Hit || k == RelKind::Harm || k == RelKind::ShotEnd ? kLaneCombat : k == RelKind::Text || k == RelKind::ChatResult ? kLaneChat : kLaneSession;
}
// Over: it ended and the game did not say how.
enum class MissionSt : uint8_t { None = 0, Running = 1, Passed = 2, Failed = 3, Over = 4 };
constexpr uint8_t kMissionCut = 8; // with the state: the mission's game is showing a cutscene
enum class ChatEnd : uint8_t { Sent = 0, TooFast = 1, Refused = 2, NoAnswer = 3 }; // NoAnswer: never sent, the client's own verdict
// What the server answered to a use key (UseMsg). Gone: that mark is not there any more, or is
// another by now. NotNow: the player is dead, loading or between worlds. Refused: a script said no.
enum class UseEnd : uint8_t { Done = 0, Gone = 1, TooFar = 2, TooSoon = 3, NotNow = 4, Refused = 5, NoAnswer = 6 }; // NoAnswer: the client's own verdict
// Why a Connect was refused. NameKept: its saved record is another key's. Script: a script turned it away (with a text).
enum class Refusal : uint8_t { Unknown = 0, Full = 1, NameInUse = 2, NameKept = 3, TooMany = 4, Script = 5 };
inline const char* refusal_text(Refusal r) {
    switch (r) {
    case Refusal::Full: return "the server is full";
    case Refusal::NameInUse: return "someone with that name is playing";
    case Refusal::NameKept: return "that name belongs to another player's key";
    case Refusal::TooMany: return "too many players from this address";
    case Refusal::Script: return "the server's script said no";
    case Refusal::Unknown: break;
    }
    return "the server did not say why";
}
constexpr uint8_t kHarmKill = 255;
constexpr uint16_t kHarmKilled = 0xFFFF; // in a Harm message's total
inline uint16_t harm_who(int attacker, uint8_t owner_gen) { return static_cast<uint16_t>((attacker & 0x0FFF) | ((owner_gen & 15) << 12)); }
// Why the server ended a session.
enum class Bye : uint8_t { Gone = 0, Kicked = 1, Banned = 2, Closing = 3 };
// kFlagTeleport: this state is a jump, not motion (fast travel, a loaded save).
// kFlagMeta and kFlagGone exist only in snapshot records: a description follows / the entity is no more.
// The top three bits of a record's flags are the generation of whatever holds that id.
// kFlagDead: from a client, its game says the player is dead; in a snapshot, the server says so.
// kFlagAway exists only in a State: the client's game is not running (a loading screen, a
// pause); what it sends is its last place, repeated. (In a record those bits are the generation.)
enum : uint8_t { kFlagVehicle = 1, kFlagTeleport = 2, kFlagMeta = 4, kFlagGone = 8, kFlagDead = 16, kFlagAway = 32 };
constexpr uint8_t kFlagsFromClient = kFlagVehicle | kFlagTeleport | kFlagDead | kFlagAway;
constexpr uint8_t kFlagsOfEntity = kFlagVehicle | kFlagTeleport;
constexpr uint8_t kFlagsOfOwned = kFlagTeleport | kFlagDead; // what a client may say of a thing it owns
constexpr uint8_t kFlagsInRecord = kFlagVehicle | kFlagTeleport | kFlagGone | kFlagDead;
enum class Kind : uint8_t { Player = 0, Ped = 1, Vehicle = 2 };

// Ids: players are their slot. Everything else has an id the server gave it, from kEntityBase
// up, which says nothing of whose it is: a thing's description (Meta) names its owner and the
// owner's own index for it, and the id stays with the thing when either changes.
constexpr uint16_t kEntityBase = 1024;
constexpr int kMaxOwned = 64;
// The last index is the car its owner last drove and left: heard from any player, not only
// from the street's authority, and from anywhere, so it stays where it was parked for everyone.
constexpr int kParkedK = kMaxOwned - 1;
// Below kMissionK0: street life, heard only from the street's authority. From it up to the
// parked car's: what a mission of the owner's game made (its actors, their cars), heard from
// any player and shown to all, so one player's mission is there for the others too.
constexpr int kMissionK0 = 40;
constexpr uint16_t kNoLink = 0xFFFF;
inline bool is_entity(uint16_t id) { return id >= kEntityBase && id != kNoLink; }
inline bool parked_k(int k) { return k == kParkedK; }
inline bool mission_k(int k) { return k >= kMissionK0 && k < kParkedK; }

// Ped bits travel together. Aim is yaw from +Y and pitch in degrees, only when aiming.
enum : uint8_t { kPedAim = 1, kPedRagdoll = 2, kPedCover = 4, kPedArmed = 8 };
// More of a ped's posture (`ped2`), each only what its game could tell.
// kPedAway is the server's to say, of a player: its game is not running (see kFlagAway).
enum : uint8_t { kPedJump = 1, kPedClimb = 2, kPedFall = 4, kPedSwim = 8, kPedReload = 16, kPedChute = 32, kPedAway = 64 };
// How a ped moves, as its own game says (`move`): its gait in the low two bits (0: not said,
// 1 walking, 2 running, 3 sprinting), and whether it is getting into or out of a vehicle.
enum : uint8_t { kMoveGait = 3, kMoveEnter = 4, kMoveExit = 8 };
// kCarWrecked: it is destroyed (it burnt out, or blew up); kCarBurning: it is on fire now.
// kCarSteer: a byte follows the switches, `steer`, how far its front wheels are turned.
enum : uint8_t { kCarEngine = 1, kCarLights = 2, kCarSiren = 4, kCarHorn = 8, kCarDoors = 16, kCarWrecked = 32, kCarBurning = 64, kCarSteer = 128 };
constexpr uint8_t kCarOnBits = kCarEngine | kCarLights | kCarSiren | kCarHorn | kCarWrecked | kCarBurning; // what `on` can say
constexpr uint8_t kDoorMask = 63; // up to four side doors, hood and trunk
struct Detail {
    uint8_t ped = 0, yaw = 0;
    int8_t pitch = 0;
    uint8_t known = 0, on = 0, open = 0; // which car switches this game can read, which are on, which doors are open
    uint8_t ped2 = 0, move = 0;
    uint32_t weapon = 0;                 // with kPedArmed: the weapon in hand, as the game names it (0: it did not say)
    int8_t tilt_pitch = 0, tilt_roll = 0; // a vehicle's nose up and lean, in steps of 180/128 degrees
    int8_t steer = 0;                     // with kCarSteer: its front wheels' angle, degrees, -90..90 (positive: to the left)
    bool operator==(const Detail&) const = default;
};
// kLookHealth alone is also how a ped's health travels: in its game's own points, kept by the server.
enum : uint8_t { kLookPaint = 1, kLookHealth = 2, kLookBroken = 4, kLookTyres = 8, kLookWindows = 16, kLookEngine = 32 };
constexpr uint16_t kMaxLookHealth = 10000;
struct VehicleLook {
    uint8_t known = 0, broken = 0;
    uint32_t primary = 0, secondary = 0;
    uint16_t health = 0;
    uint8_t tyres = 0, windows = 0; // burst tyres, windows that are gone: a bit each, up to eight
    uint16_t engine = 0;            // the engine's health, 0..1000
    bool operator==(const VehicleLook&) const = default;
};

// What a thing is, as far as another game needs to know to draw it. Sent with the first
// record of an id, on every change, and every 2 s.
//   Player:  model = the ped, model2 = the vehicle it sits in (0: on foot),
//            car = that vehicle's id (kNoLink: the server knows none), seat = which seat (0: the driver's).
//            From a client, `car` is the car it says it is in: one it saw (a parked car, another
//            player's), or kNoLink for one of its own game the server has not numbered yet.
//   Vehicle: model = the vehicle, model2 = its driver's ped (0: empty).
//   Ped:     model = the ped; look.health = its health, kept by the server.
//   Ped and Vehicle: owner = whose game has it (kNoLink: nobody's, the server keeps it where it
//            stands), k = that game's index for it (which says what it is: street life, a
//            mission's, the car a player left).
// On the wire `car` and `owner` share two bytes, `seat` and `k` one.
struct Meta {
    uint64_t model = 0, model2 = 0;
    uint16_t car = kNoLink;
    uint8_t seat = 0;
    uint8_t room = 0; // only in what a passenger's game says: how many passenger seats that car has there (0: it does not say)
    uint16_t owner = kNoLink;
    uint8_t k = 0;
    Kind kind = Kind::Player;
    VehicleLook look;
    bool operator==(const Meta&) const = default;
};
inline bool is_parked(const Meta& m) { return m.kind != Kind::Player && parked_k(m.k); }
inline bool is_mission(const Meta& m) { return m.kind != Kind::Player && mission_k(m.k); }
constexpr size_t kMetaSize = 8 + 8 + 2 + 1 + 1;

struct ChallengeMsg { uint64_t nonce = 0, cookie = 0; uint8_t server_pub[32] = {}; };
// has_id: the player's own key and its signature over id_text() of this very handshake,
// so the proof cannot be lifted into another one.
struct ConnectMsg { uint64_t nonce = 0, cookie = 0; uint8_t client_pub[32] = {}; std::string name; bool has_id = false; uint8_t id_pub[32] = {}, id_sig[64] = {}; };
constexpr size_t kIdText = 6 + 32 + 32 + 8;
inline void id_text(uint8_t out[kIdText], const uint8_t server_pub[32], const uint8_t client_pub[32], uint64_t nonce) {
    std::memcpy(out, "mp-id1", 6); std::memcpy(out + 6, server_pub, 32); std::memcpy(out + 38, client_pub, 32);
    for (int i = 0; i < 8; ++i) out[70 + i] = static_cast<uint8_t>(nonce >> (8 * i));
}
constexpr size_t kPrefix = 4;                       // what stays readable in a sealed message: the header,
constexpr size_t kClientPrefix = 4 + 2;             // from a client also its slot,
constexpr size_t kConnectPrefix = 4 + 8 + 8 + 32;   // and in Connect the key exchange instead
struct WelcomeMsg {
    uint16_t id = 0; uint32_t token = 0; uint16_t tick_rate = 0; uint64_t server_time = 0;
    uint8_t max_street = 0; // how many street pedestrians and vehicles the server takes from one player
    bool has_spawn = false; // the server's saved world knows this name: where it was when it left
    Vec3 spawn; float spawn_heading = 0;
};
struct StateMsg {
    uint32_t token = 0, seq = 0;
    uint64_t client_time = 0; // the client's own clock at send: echoed back for RTT
    uint64_t sample_time = 0; // when this state was sampled, in the client's estimate of server time
    uint16_t rel_ack[kLanes] = {}; // per lane: the highest reliable message received in order
    Vec3 pos, vel;
    float heading = 0;
    uint8_t flags = 0;
    uint8_t heard = 0; // the life this client knows itself to be in (its low seven bits), and 128 if it knows it is dead
    // Kind is not sent: a State is a player. On foot (no kFlagVehicle) `car` and `seat` are what
    // it is getting into: an id, or below kMaxOwned an index of its own street.
    Meta meta;
    bool has_detail = false;
    Detail detail;
};
struct SnapshotHeader {
    uint32_t seq = 0;
    uint64_t server_time = 0;      // at send
    uint64_t echo_client_time = 0; // the newest State.client_time from this client (0: none)
    uint32_t hold_us = 0;          // how long the server held that State before this reply
    uint32_t ack_seq = 0;
    uint16_t car = kNoLink;        // the server's id for the car this client drives, or the one it left
    uint8_t world = 0;             // which of the server's worlds this client is in: it sees only what is in the same one
    uint8_t health = 0;            // this client's health as the server keeps it, 0..100 (0: dead)
    uint8_t you = 0;               // kYouAuthority: this client's game is the one that populates its street
    uint8_t life = 0;              // changes on respawn
    uint8_t epoch = 0;             // how many times (mod 256) the server has moved this client to another world: see wire_token
    uint16_t ride = kNoLink;       // the car this client sits in as a passenger, as everyone is shown it,
    uint8_t seat = 0;              // and the seat it was given there (with a car: 0 means it was full, and it is in none)
    uint16_t hurt = 0;             // health this client lost to others in this life, in all (it wraps): the client takes what is new of it
    uint8_t count = 0;
};
// Everything a client says carries its token, and in the token's top byte the epoch it knew
// then: the server moved it to another world (a new epoch), and what it did before it heard
// of that (a shot, a state, a list of its street) is of the world it was in, and is not heard in
// the new one. Until a state of the new epoch comes it is shown nowhere and nothing hits it.
inline uint32_t wire_token(uint32_t token, uint8_t epoch) { return token ^ (static_cast<uint32_t>(epoch) << 24); }
// kYouHost: this client is the session's host: its game's time and weather are everyone's.
// kYouCovered: another player's game populates the street here (not the authority, and no such
// player near: nobody does, and this game keeps its own street to itself).
enum : uint8_t { kYouAuthority = 1, kYouHost = 2, kYouCovered = 4 };
struct EntityRecord {
    uint16_t id = 0;
    Vec3 pos, vel;
    float heading = 0;
    uint8_t flags = 0;
    uint8_t age_ms = 0; // snapshot server_time minus this state's sample time, capped at 255
    uint8_t gen = 0;    // 0..7
    bool has_meta = false;
    Meta meta;
    bool has_detail = false;
    Detail detail;
};
// One thing a client owns, in an Entities message. A message carries part of the list:
// the server forgets a thing its owner has not listed for a second.
struct OwnedEntity {
    uint8_t k = 0;   // 0..kMaxOwned-1: the client's own index for it
    uint8_t gen = 0; // the client changes it when it reuses `k` for something else
    Kind kind = Kind::Ped;
    uint64_t model = 0, model2 = 0;
    Vec3 pos, vel;
    float heading = 0;
    uint8_t flags = 0;
    bool has_detail = false;
    Detail detail;
    VehicleLook look;
};
constexpr int kMaxEntitiesPerMsg = 28; // what fits one datagram
struct EntitiesMsg {
    uint32_t token = 0;
    uint64_t sample_time = 0;
    uint8_t count = 0;
    OwnedEntity e[kMaxEntitiesPerMsg];
};
struct ReliableMsg { uint16_t id = 0; RelKind kind = RelKind::PlayerJoined; uint16_t player = 0; std::string name; uint16_t other = 0; uint8_t value = 0; std::string text; uint8_t damage = 0, life = 0; uint16_t hp = 0; };
struct SetVarMsg { uint32_t token = 0; std::string key, value; };
// What this client's game has done, in all, to the ped `id` (generation `gen` as its records
// say): health taken, or kHarmKilled. A running total, so a repeat or a lost copy does no harm.
struct HarmMsg { uint32_t token = 0; uint16_t id = 0; uint8_t gen = 0; uint16_t total = 0; Cause cause = Cause::Unknown; };
// C->S Use: the player pressed the use key inside mark `mark` (a MarkKind::Use), as it was set
// the `gen`th time. Said again until the server's Answer; the same `seq` gets the same answer.
struct UseMsg { uint32_t token = 0, seq = 0; uint16_t mark = 0, gen = 0; };
// S->C Answer: what became of a Use (`result`: a UseEnd) or of a projectile's end (0: heard,
// 1: not taken) that this client said as number `seq`.
enum class Answered : uint8_t { Use = 1, Projectile = 2 };
struct AnswerMsg { Answered what = Answered::Use; uint32_t seq = 0; uint8_t result = 0; };
// S->C Look: is there a wall between `from` and `to`, in this client's game? `body`: `to` is the
// middle of someone standing: a wall only if it hides the head and the feet too. Said again until
// the Saw with its number comes, or until it is too late; the same number gets the same answer.
struct LookMsg { uint32_t id = 0; Vec3 from, to; bool body = false; };
enum class Sight : uint8_t { Unknown = 0, Open = 1, Wall = 2 };
struct SawMsg { uint32_t token = 0, id = 0; Sight saw = Sight::Unknown; };
// What a client's game can do (Ready). A bit each, named by kAbleNames.
enum : uint32_t {
    kAblePeds = 1u << 0, kAbleCars = 1u << 1, kAbleSeats = 1u << 2, kAbleEnterExit = 1u << 3, kAbleWalk = 1u << 4, kAblePostures = 1u << 5,
    kAbleCarDetails = 1u << 6, kAbleSteering = 1u << 7, kAbleWrecks = 1u << 8, kAbleShots = 1u << 9, kAbleBullets = 1u << 10, kAbleExplosions = 1u << 11,
    kAbleThrown = 1u << 12, kAbleSight = 1u << 13, kAbleChat = 1u << 14, kAbleControls = 1u << 15, kAbleTags = 1u << 16, kAbleStreet = 1u << 17,
    kAbleMissions = 1u << 18, kAbleWorld = 1u << 19, kAbleLoading = 1u << 20, kAbleRays = 1u << 21,
    kAbleDying = 1u << 22, // its player dies there when the server says so
};
constexpr const char* kAbleNames[] = {"players", "cars", "seats", "enter-exit", "walk", "postures", "car-details", "steering", "wrecks", "shots", "bullets",
                                      "explosions", "thrown", "sight", "chat", "controls", "tags", "street", "missions", "world", "loading", "rays", "dying"};
constexpr int kAbleCount = static_cast<int>(sizeof kAbleNames / sizeof *kAbleNames);
constexpr uint32_t kAbleAll = (1u << kAbleCount) - 1;
inline std::string able_text(uint32_t bits) {
    std::string out;
    for (int i = 0; i < kAbleCount; ++i) if (bits & (1u << i)) { if (!out.empty()) out += ' '; out += kAbleNames[i]; }
    return out.empty() ? "none" : out;
}
enum class ClientKind : uint8_t { Unknown = 0, Game = 1, Headless = 2 };
struct Ready {
    ClientKind kind = ClientKind::Unknown;
    bool off = false;        // the plugin has just switched itself off
    uint32_t build = 0;      // the game's, as its image says
    uint32_t on = 0;         // switched on by its player
    uint32_t can = 0;        // the game has what it takes, now
    uint32_t lost = 0;       // it had, until a native faulted
    uint32_t proven = 0;     // seen to work in this session
    uint16_t faults = 0;     // native faults so far
    uint64_t last_fault = 0; // the last native that did
    bool operator==(const Ready&) const = default;
};
struct ReadyMsg { uint32_t token = 0, seq = 0; Ready r; };
struct FireMsg {
    uint32_t token = 0;
    uint64_t view_time = 0; // server time of the picture the shooter aimed at
    Vec3 origin, dir;
    uint16_t reach_cm = 0; // centimetres to what the bullet hit in the shooter's game (0: it did not look)
    bool wall = false;     // what it hit is the map itself, which is the same in every game: nothing past it is hit
    uint32_t weapon = 0;   // as the game names it (0: not said): the other games fire the same
    // Players near the line of fire who were drawn where they had been a moment before `view_time`
    // (ClientConfig::walk_late), and how long before: each is judged by its own moment.
    struct Late { uint16_t id = 0; uint8_t by = 0; } late[4]; // `by`: in steps of 2 ms
    uint8_t late_n = 0;
};
// C->S Mission: what this client's game says of the mission it runs. The server keeps one
// for each world; whoever started it is heard until it ends.
struct MissionMsg { uint32_t token = 0, seq = 0; uint8_t state = 0, stage = 0; std::string name, goal; };

constexpr size_t kMaxChat = kMaxText - kMaxName - 2; // room in Text for the name and ": "
struct ChatMsg { uint32_t token = 0, seq = 0; std::string_view text; };
// A bullet (a ray: `dir` is its direction, `reach_dm` how far it went) or one step in the life
// of a projectile (a thrown or launched thing, `pid` its shooter's number for it): where it
// is and how fast (`dir` is its velocity, m/s), or where it ended, and with what explosion.
// Ended: it was picked up, sank, was taken away: no explosion. Lost: its game stopped seeing it
// and cannot say whether it blew up: it is only taken off the others' screens, and hurts nobody.
enum class ShotKind : uint8_t { Bullet = 0, Flying = 1, Ended = 2, Exploded = 3, Lost = 4 };
inline bool is_end(ShotKind k) { return k >= ShotKind::Ended; }
struct Shot {
    uint16_t shooter = 0;
    uint8_t gen = 0;
    ShotKind kind = ShotKind::Bullet;
    uint8_t pid = 0, aux = 0; // aux: the explosion's type as the shooter's game names it
    uint32_t weapon = 0;
    Vec3 origin, dir;
    uint16_t reach_dm = 0; // decimetres; a bullet's only
};
constexpr size_t kShotSize = 26;
constexpr int kMaxShotsPerMsg = 44;
static_assert(kPrefix + 1 + kMaxShotsPerMsg * kShotSize + kSealOverhead <= kMaxDatagram);
struct ShotsMsg { uint8_t count = 0; Shot shots[kMaxShotsPerMsg]; };
// Each says where the thing was first seen and how long ago (`age_ms`; kNoAge: it was never seen
// before it ended). Whichever of them arrives first tells the server of the launch, so a lost
// packet, or a thing too fast to be heard of near the hand, leaves no flight without a beginning.
constexpr uint16_t kNoAge = 0xFFFF;
struct ProjectileMsg { uint32_t token = 0, seq = 0; uint8_t pid = 0; ShotKind kind = ShotKind::Flying; uint8_t aux = 0; uint32_t weapon = 0; Vec3 pos, vel; Vec3 from = {}; uint16_t age_ms = kNoAge; };

constexpr size_t kSnapshotHeaderSize = 4 + 4 + 8 + 8 + 4 + 4 + 2 + 1 + 1 + 2 + 1 + 1 + 1 + 1 + 2 + 1;
constexpr size_t kRecordSize = 20;
constexpr size_t kMaxRecords = (kMaxDatagram - kSealOverhead - kSnapshotHeaderSize) / kRecordSize;

inline bool valid_name(const std::string& s) {
    if (s.empty() || s.size() > kMaxName) return false;
    return std::all_of(s.begin(), s.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-';
    });
}

inline void begin(Writer& w, Msg t) { w.u16(kMagic); w.u8(kProtocol); w.u8(static_cast<uint8_t>(t)); }
// From a client, after the key exchange: the slot follows the header.
inline void begin_client(Writer& w, Msg t, uint16_t slot) { begin(w, t); w.u16(slot); }
// The version of a datagram that carries our magic but another version, 0 otherwise.
inline uint8_t other_version(const uint8_t* b, size_t n) {
    return n >= 4 && b[0] == (kMagic & 0xFF) && b[1] == (kMagic >> 8) && b[2] != kProtocol ? b[2] : 0;
}
inline size_t encode_version_reply(uint8_t* b) { b[0] = kMagic & 0xFF; b[1] = kMagic >> 8; b[2] = kProtocol; b[3] = kVersionReply; return 4; }
inline bool parse_header(Reader& r, Msg& t) {
    uint16_t m = r.u16(); uint8_t v = r.u8(); uint8_t ty = r.u8();
    if (!r.ok() || m != kMagic || v != kProtocol || ty < 1 || ty > kLastMsg) return false;
    t = static_cast<Msg>(ty);
    return true;
}

// --- quantization -----------------------------------------------------------
inline int32_t q_xy(float m) { return static_cast<int32_t>(std::lround(std::clamp(m, -kWorldXY, kWorldXY) * 100.0f)); } // 1 cm, i24
inline int16_t q_z(float m) { return static_cast<int16_t>(std::lround(std::clamp(m, -kWorldZ, kWorldZ) * 50.0f)); }       // 2 cm
inline int16_t q_vel(float v) { return static_cast<int16_t>(std::lround(std::clamp(v, -327.0f, 327.0f) * 100.0f)); }     // 1 cm/s
inline uint16_t q_heading(float h) {
    const float two_pi = 6.2831853f;
    float t = std::fmod(h, two_pi); if (t < 0) t += two_pi;
    return static_cast<uint16_t>(std::lround(t / two_pi * 65535.0f));
}
inline float dq_heading(uint16_t q) { return wrap_angle(static_cast<float>(q) / 65535.0f * 6.2831853f); }

inline void put_vel(Writer& w, Vec3 v) { w.i16(q_vel(v.x)); w.i16(q_vel(v.y)); w.i16(q_vel(v.z)); }
inline Vec3 get_vel(Reader& r) { float x = r.i16() / 100.0f, y = r.i16() / 100.0f, z = r.i16() / 100.0f; return {x, y, z}; }

// --- messages ---------------------------------------------------------------
inline size_t encode_hello(uint64_t nonce, uint8_t* b, size_t cap) {
    Writer w(b, cap); begin(w, Msg::Hello); w.u64(nonce);
    while (w.ok() && w.size() < kHelloSize) w.u8(0);
    return w.size();
}
inline size_t encode(const ChallengeMsg& m, uint8_t* b, size_t cap) { Writer w(b, cap); begin(w, Msg::Challenge); w.u64(m.nonce); w.u64(m.cookie); w.bytes(m.server_pub, 32); return w.size(); }
inline bool decode(ChallengeMsg& m, Reader& r) { m.nonce = r.u64(); m.cookie = r.u64(); r.bytes(m.server_pub, 32); return r.ok(); }

// Connect: the first kConnectPrefix bytes are the clear part, the name is the sealed part.
inline size_t encode(const ConnectMsg& m, uint8_t* b, size_t cap) { Writer w(b, cap); begin(w, Msg::Connect); w.u64(m.nonce); w.u64(m.cookie); w.bytes(m.client_pub, 32); w.str(m.name); w.u8(m.has_id ? 1 : 0); if (m.has_id) { w.bytes(m.id_pub, 32); w.bytes(m.id_sig, 64); } return w.size(); }
inline bool decode_connect_clear(ConnectMsg& m, Reader& r) { m.nonce = r.u64(); m.cookie = r.u64(); r.bytes(m.client_pub, 32); return r.ok(); }
inline bool decode_connect_name(ConnectMsg& m, Reader& r) {
    m.name = r.str(kMaxName);
    const uint8_t has = r.u8();
    m.has_id = has == 1;
    if (m.has_id) { r.bytes(m.id_pub, 32); r.bytes(m.id_sig, 64); }
    return r.ok() && has <= 1 && !r.left() && valid_name(m.name);
}

inline size_t encode(const WelcomeMsg& m, uint8_t* b, size_t cap) {
    Writer w(b, cap); begin(w, Msg::Welcome); w.u16(m.id); w.u32(m.token); w.u16(m.tick_rate); w.u64(m.server_time);
    w.u8(m.max_street); w.u8(m.has_spawn ? 1 : 0); w.f32(m.spawn.x); w.f32(m.spawn.y); w.f32(m.spawn.z); w.f32(m.spawn_heading);
    return w.size();
}
inline bool decode(WelcomeMsg& m, Reader& r) {
    m.id = r.u16(); m.token = r.u32(); m.tick_rate = r.u16(); m.server_time = r.u64();
    m.max_street = r.u8(); m.has_spawn = r.u8() != 0; m.spawn.x = r.f32(); m.spawn.y = r.f32(); m.spawn.z = r.f32(); m.spawn_heading = r.f32();
    if (!m.spawn.finite() || !std::isfinite(m.spawn_heading)) m.has_spawn = false;
    return r.ok();
}

// The high bit of the movement heading says a detail follows. The remaining 15 bits
// give steps of about 0.011 degrees and leave the common motion record at 20 bytes.
inline uint16_t move_heading(float h, bool has_detail) {
    return static_cast<uint16_t>((q_heading(h) >> 1) | (has_detail ? 0x8000 : 0));
}
inline float read_heading(Reader& r, bool& has_detail) {
    uint16_t h = r.u16();
    has_detail = (h & 0x8000) != 0;
    return dq_heading(static_cast<uint16_t>((h & 0x7FFF) << 1));
}
// The first byte: the ped's four bits, then which parts follow: 16 the car's switches,
// 32 more posture, 64 a tilt, 128 how it moves. A weapon follows whenever the ped is armed.
inline size_t detail_size(const Detail& d) {
    return 1u + ((d.ped & kPedAim) ? 2u : 0u) + ((d.ped & kPedArmed) ? 4u : 0u) + (d.known ? 2u : 0u) + ((d.known & kCarDoors) ? 1u : 0u) + ((d.known & kCarSteer) ? 1u : 0u) +
           (d.ped2 ? 1u : 0u) + (d.tilt_pitch || d.tilt_roll ? 2u : 0u) + (d.move ? 1u : 0u);
}
inline void put_detail(Writer& w, const Detail& d) {
    const bool tilt = d.tilt_pitch || d.tilt_roll;
    w.u8(static_cast<uint8_t>((d.ped & 15) | (d.known ? 16 : 0) | (d.ped2 ? 32 : 0) | (tilt ? 64 : 0) | (d.move ? 128 : 0)));
    if (d.ped & kPedAim) { w.u8(d.yaw); w.u8(static_cast<uint8_t>(d.pitch)); }
    if (d.ped & kPedArmed) w.u32(d.weapon);
    if (d.known) {
        w.u8(d.known); w.u8(d.on);
        if (d.known & kCarDoors) w.u8(d.open);
        if (d.known & kCarSteer) w.u8(static_cast<uint8_t>(d.steer));
    }
    if (d.ped2) w.u8(d.ped2);
    if (tilt) { w.u8(static_cast<uint8_t>(d.tilt_pitch)); w.u8(static_cast<uint8_t>(d.tilt_roll)); }
    if (d.move) w.u8(d.move);
}
inline bool get_detail(Reader& r, Detail& d) {
    uint8_t bits = r.u8();
    d = {};
    d.ped = bits & 15;
    if (d.ped & kPedAim) {
        d.yaw = r.u8(); d.pitch = static_cast<int8_t>(r.u8());
        if (d.pitch < -90 || d.pitch > 90) return false;
    }
    if (d.ped & kPedArmed) d.weapon = r.u32();
    if (bits & 16) {
        d.known = r.u8(); d.on = r.u8();
        if (!d.known || (d.on & ~(d.known & kCarOnBits))) return false;
        if (d.known & kCarDoors) { d.open = r.u8(); if (d.open & ~kDoorMask) return false; }
        if (d.known & kCarSteer) { d.steer = static_cast<int8_t>(r.u8()); if (d.steer < -90 || d.steer > 90) return false; }
    }
    if (bits & 32) { d.ped2 = r.u8(); if (!d.ped2 || (d.ped2 & ~127)) return false; }
    if (bits & 64) {
        d.tilt_pitch = static_cast<int8_t>(r.u8()); d.tilt_roll = static_cast<int8_t>(r.u8());
        if ((!d.tilt_pitch && !d.tilt_roll) || d.tilt_pitch == -128 || d.tilt_roll == -128) return false;
    }
    if (bits & 128) { d.move = r.u8(); if (!d.move || (d.move & ~15) || (d.move & (kMoveEnter | kMoveExit)) == (kMoveEnter | kMoveExit)) return false; }
    return r.ok();
}
// What of a detail belongs to a ped, and what to a vehicle.
inline bool ped_part(const Detail& d) { return d.ped || d.ped2 || d.move || d.yaw || d.pitch || d.weapon; }
inline bool car_part(const Detail& d) { return d.known || d.on || d.open || d.tilt_pitch || d.tilt_roll || d.steer; }
inline Detail car_only(Detail d) { d.ped = d.ped2 = d.move = d.yaw = 0; d.pitch = 0; d.weapon = 0; return d; } // a car goes on showing what it shows when its driver is dead
inline size_t look_size(const VehicleLook& v) {
    return 1u + ((v.known & kLookPaint) ? 8u : 0u) + ((v.known & kLookHealth) ? 2u : 0u) + ((v.known & kLookBroken) ? 1u : 0u) +
           ((v.known & kLookTyres) ? 1u : 0u) + ((v.known & kLookWindows) ? 1u : 0u) + ((v.known & kLookEngine) ? 2u : 0u);
}
inline void put_look(Writer& w, const VehicleLook& v) {
    w.u8(v.known);
    if (v.known & kLookPaint) { w.u32(v.primary); w.u32(v.secondary); }
    if (v.known & kLookHealth) w.u16(v.health);
    if (v.known & kLookBroken) w.u8(v.broken);
    if (v.known & kLookTyres) w.u8(v.tyres);
    if (v.known & kLookWindows) w.u8(v.windows);
    if (v.known & kLookEngine) w.u16(v.engine);
}
inline bool get_look(Reader& r, VehicleLook& v) {
    v = {};
    v.known = r.u8();
    if (v.known & ~63) return false;
    if (v.known & kLookPaint) { v.primary = r.u32(); v.secondary = r.u32(); if (!(v.primary || v.secondary)) return false; }
    if (v.known & kLookHealth) { v.health = r.u16(); if (v.health > kMaxLookHealth) return false; }
    if (v.known & kLookBroken) { v.broken = r.u8(); if (v.broken & ~kDoorMask) return false; }
    if (v.known & kLookTyres) v.tyres = r.u8();
    if (v.known & kLookWindows) v.windows = r.u8();
    if (v.known & kLookEngine) { v.engine = r.u16(); if (v.engine > 1000) return false; }
    return r.ok();
}
inline void put_meta(Writer& w, const Meta& m) {
    const bool player = m.kind == Kind::Player;
    w.u64(m.model); w.u64(m.model2); w.u16(player ? m.car : m.owner); w.u8(player ? m.seat : m.k);
    w.u8(static_cast<uint8_t>(static_cast<uint8_t>(m.kind) | (m.look.known ? 128 : 0)));
    if (m.look.known) put_look(w, m.look);
}
inline bool get_meta(Reader& r, Meta& m) {
    m = {};
    m.model = r.u64(); m.model2 = r.u64();
    const uint16_t who = r.u16(); const uint8_t which = r.u8();
    uint8_t k = r.u8();
    if (!r.ok() || (k & 127) > static_cast<uint8_t>(Kind::Vehicle)) return false;
    m.kind = static_cast<Kind>(k & 127);
    if (m.kind == Kind::Player) { m.car = who; m.seat = which; if (m.seat > 15 || (m.car != kNoLink && !is_entity(m.car))) return false; }
    else { m.owner = who; m.k = which; if (m.k >= kMaxOwned || (m.owner != kNoLink && m.owner >= kEntityBase)) return false; }
    if (!(k & 128)) return true;
    if (!get_look(r, m.look) || !m.look.known) return false;
    if (m.kind == Kind::Ped) return m.look.known == kLookHealth;
    return m.kind == Kind::Vehicle || m.model2 != 0;
}

// The sealed client messages: after the header and the slot (begin_client), the rest.
inline size_t encode(const StateMsg& m, uint16_t slot, uint8_t* b, size_t cap) {
    Writer w(b, cap); begin_client(w, Msg::State, slot);
    w.u32(m.token); w.u32(m.seq); w.u64(m.client_time); w.u64(m.sample_time);
    for (uint16_t a : m.rel_ack) w.u16(a);
    w.f32(m.pos.x); w.f32(m.pos.y); w.f32(m.pos.z); put_vel(w, m.vel); w.u16(move_heading(m.heading, m.has_detail)); w.u8(m.flags);
    w.u64(m.meta.model); w.u64(m.meta.model2); w.u16(m.meta.car); w.u8(static_cast<uint8_t>((m.meta.seat & 15) | (m.meta.room << 4))); w.u8(m.heard);
    if (m.has_detail) { put_detail(w, m.detail); put_look(w, m.meta.look); }
    return w.size();
}
inline bool decode(StateMsg& m, Reader& r) {
    m.token = r.u32(); m.seq = r.u32(); m.client_time = r.u64(); m.sample_time = r.u64();
    for (uint16_t& a : m.rel_ack) a = r.u16();
    m.pos.x = r.f32(); m.pos.y = r.f32(); m.pos.z = r.f32(); m.vel = get_vel(r); m.heading = read_heading(r, m.has_detail); m.flags = r.u8();
    m.meta = {};
    m.meta.model = r.u64(); m.meta.model2 = r.u64(); m.meta.car = r.u16(); const uint8_t seat = r.u8(); m.meta.seat = seat & 15; m.meta.room = seat >> 4; m.heard = r.u8(); m.meta.kind = Kind::Player;
    m.detail = {}; m.meta.look = {};
    if (m.has_detail && (!get_detail(r, m.detail) || !get_look(r, m.meta.look))) return false;
    return r.ok() && r.left() == 0;
}

constexpr size_t kOwnedSize = 1 + 1 + 8 + 8 + 12 + 6 + 2 + 1;
static_assert(kClientPrefix + 13 + kMaxEntitiesPerMsg * kOwnedSize + kSealOverhead <= kMaxDatagram);
inline size_t encode(const EntitiesMsg& m, uint16_t slot, uint8_t* b, size_t cap) {
    if (m.count > kMaxEntitiesPerMsg) return 0;
    Writer w(b, cap); begin_client(w, Msg::Entities, slot);
    w.u32(m.token); w.u64(m.sample_time); w.u8(m.count);
    for (int i = 0; i < m.count; ++i) {
        const OwnedEntity& e = m.e[i];
        w.u8(e.k); w.u8(static_cast<uint8_t>(static_cast<uint8_t>(e.kind) | (e.gen << 4))); w.u64(e.model); w.u64(e.model2);
        w.f32(e.pos.x); w.f32(e.pos.y); w.f32(e.pos.z); put_vel(w, e.vel); w.u16(move_heading(e.heading, e.has_detail)); w.u8(e.flags);
        if (e.has_detail) { put_detail(w, e.detail); put_look(w, e.look); }
    }
    return w.size();
}
inline bool decode(EntitiesMsg& m, Reader& r) {
    m.token = r.u32(); m.sample_time = r.u64(); m.count = r.u8();
    if (!r.ok() || m.count > kMaxEntitiesPerMsg || r.left() < static_cast<size_t>(m.count) * kOwnedSize) return false;
    uint64_t seen = 0;
    for (int i = 0; i < m.count; ++i) {
        OwnedEntity& e = m.e[i];
        e.k = r.u8();
        uint8_t kg = r.u8();
        e.gen = kg >> 4;
        if ((kg & 15) != static_cast<uint8_t>(Kind::Ped) && (kg & 15) != static_cast<uint8_t>(Kind::Vehicle)) return false;
        e.kind = static_cast<Kind>(kg & 15);
        e.model = r.u64(); e.model2 = r.u64();
        e.pos.x = r.f32(); e.pos.y = r.f32(); e.pos.z = r.f32(); e.vel = get_vel(r); e.heading = read_heading(r, e.has_detail); e.flags = r.u8();
        if (e.k >= kMaxOwned || (seen & (uint64_t{1} << e.k))) return false;
        seen |= uint64_t{1} << e.k;
        e.detail = {}; e.look = {};
        if (e.has_detail && (!get_detail(r, e.detail) || !get_look(r, e.look))) return false;
    }
    return r.ok() && r.left() == 0;
}

// The least a server may be told to spend on a client per tick: a snapshot's header and one
// record with everything that can follow it. With less, that record would never go out.
constexpr size_t kMaxDetailSize = 1 + 2 + 4 + 2 + 1 + 1 + 1 + 2 + 1, kMaxLookSize = 1 + 8 + 2 + 1 + 1 + 1 + 2;
constexpr size_t kMinTickBytes = kSealOverhead + kSnapshotHeaderSize + kRecordSize + kMetaSize + kMaxLookSize + kMaxDetailSize;
constexpr int min_client_kbps(int tick_rate) { return static_cast<int>((kMinTickBytes * static_cast<size_t>(tick_rate) + 124) / 125); }
inline void encode(const SnapshotHeader& h, Writer& w) {
    begin(w, Msg::Snapshot);
    w.u32(h.seq); w.u64(h.server_time); w.u64(h.echo_client_time); w.u32(h.hold_us); w.u32(h.ack_seq); w.u16(h.car); w.u8(h.world); w.u8(h.epoch); w.u16(h.ride); w.u8(h.seat); w.u8(h.health); w.u8(h.you); w.u8(h.life); w.u16(h.hurt); w.u8(h.count);
}
constexpr size_t kSnapshotCountOffset = kSnapshotHeaderSize - 1;
inline bool decode(SnapshotHeader& h, Reader& r) {
    h.seq = r.u32(); h.server_time = r.u64(); h.echo_client_time = r.u64(); h.hold_us = r.u32(); h.ack_seq = r.u32(); h.car = r.u16(); h.world = r.u8(); h.epoch = r.u8(); h.ride = r.u16(); h.seat = r.u8(); h.health = r.u8(); h.you = r.u8(); h.life = r.u8(); h.hurt = r.u16(); h.count = r.u8();
    return r.ok() && r.left() >= static_cast<size_t>(h.count) * kRecordSize; // every record has at least its movement
}
inline void encode(const EntityRecord& e, Writer& w) {
    w.u16(e.id); w.i24(q_xy(e.pos.x)); w.i24(q_xy(e.pos.y)); w.i16(q_z(e.pos.z));
    put_vel(w, e.vel); w.u16(move_heading(e.heading, e.has_detail));
    w.u8(static_cast<uint8_t>((e.flags & kFlagsInRecord) | (e.has_meta ? kFlagMeta : 0) | ((e.gen & 7) << 5))); w.u8(e.age_ms);
    if (e.has_meta) put_meta(w, e.meta);
    if (e.has_detail) put_detail(w, e.detail);
}
inline bool decode(EntityRecord& e, Reader& r) {
    e.id = r.u16();
    e.pos.x = static_cast<float>(r.i24()) / 100.0f; e.pos.y = static_cast<float>(r.i24()) / 100.0f; e.pos.z = static_cast<float>(r.i16()) / 50.0f;
    e.vel = get_vel(r); e.heading = read_heading(r, e.has_detail);
    uint8_t f = r.u8();
    e.age_ms = r.u8();
    e.flags = f & kFlagsInRecord; e.gen = f >> 5; e.has_meta = (f & kFlagMeta) != 0;
    e.meta = {}; e.detail = {};
    if (e.has_meta && !get_meta(r, e.meta)) return false;
    if (e.has_detail && !get_detail(r, e.detail)) return false;
    return r.ok();
}

// `id` counts within the lane of `kind` (lane_of). One packet carries as many as fit, one after
// the other (put_reliable): an explosion in a crowd is news for a hundred players at once.
inline void put_reliable(Writer& w, uint16_t id, RelKind kind, uint16_t player, std::string_view name, uint16_t other,
                              uint8_t value, std::string_view text, uint8_t damage, uint8_t life, uint16_t hp) {
    w.u16(id); w.u8(static_cast<uint8_t>(kind)); w.u16(player);
    w.u16(other); w.u8(value); w.str(name); w.str(text);
    if (kind == RelKind::Hit) { w.u8(damage); w.u8(life); }
    else if (kind == RelKind::Harm) { w.u16(hp); w.u8(life); } // life: 1 when `hp` is the server's count, 0 when the ped's health was never said
    else if (kind == RelKind::Mission) { w.u8(damage); w.u8(life); } // life: the epoch of the player it is told to (SnapshotHeader::epoch)
    else if (kind == RelKind::Given || kind == RelKind::Mark) w.u16(hp); // the slot now holding it; which setting of the mark
}
// A packet with one of them.
inline size_t encode_reliable(uint16_t id, RelKind kind, uint16_t player, std::string_view name, uint16_t other,
                              uint8_t value, std::string_view text, uint8_t damage, uint8_t life, uint16_t hp, uint8_t* b, size_t cap) {
    Writer w(b, cap); begin(w, Msg::Reliable);
    put_reliable(w, id, kind, player, name, other, value, text, damage, life, hp);
    return w.size();
}
inline size_t encode(const ReliableMsg& m, uint8_t* b, size_t cap) {
    return encode_reliable(m.id, m.kind, m.player, m.name, m.other, m.value, m.text, m.damage, m.life, m.hp, b, cap);
}
inline bool decode_next(ReliableMsg& m, Reader& r) { // the next one of the packet
    m.id = r.u16(); uint8_t k = r.u8(); m.player = r.u16(); m.other = r.u16(); m.value = r.u8(); m.name = r.str(kMaxName); m.text = r.str(kMaxText);
    if (!r.ok() || k < 1 || k > kLastRel) return false;
    m.kind = static_cast<RelKind>(k);
    m.damage = m.life = 0; m.hp = 0;
    if (m.kind == RelKind::Hit) {
        m.damage = r.u8(); m.life = r.u8();
        if (m.player >= kEntityBase || m.other >= kEntityBase || m.value > 100 || m.damage > 100 - m.value) return false;
    } else if (m.kind == RelKind::Harm) {
        m.hp = r.u16(); m.life = r.u8();
        if (m.hp > kMaxLookHealth || m.life > 1) return false;
    } else if (m.kind == RelKind::Mission) {
        m.damage = r.u8(); m.life = r.u8();
        if ((m.value & 7) > static_cast<uint8_t>(MissionSt::Over) || (m.value & ~(7 | kMissionCut))) return false;
    } else if (m.kind == RelKind::Mark) {
        m.hp = r.u16();
        if (m.player >= kMaxMarks || m.value > static_cast<uint8_t>(MarkKind::Use) || m.other > 255) return false;
    } else if (m.kind == RelKind::Given) {
        m.hp = r.u16();
        if (m.player >= kParkedK || !is_entity(m.other) || m.hp >= kEntityBase) return false;
    } else if (m.kind == RelKind::ShotEnd) {
        if (m.player >= kEntityBase || m.other > 7) return false;
    }
    return r.ok();
}
inline bool decode(ReliableMsg& m, Reader& r) { return decode_next(m, r) && !r.left(); } // the only one

inline size_t encode(const FireMsg& m, uint16_t slot, uint8_t* b, size_t cap) {
    Writer w(b, cap); begin_client(w, Msg::Fire, slot); w.u32(m.token); w.u64(m.view_time);
    w.f32(m.origin.x); w.f32(m.origin.y); w.f32(m.origin.z); w.f32(m.dir.x); w.f32(m.dir.y); w.f32(m.dir.z); w.u16(m.reach_cm); w.u32(m.weapon);
    w.u8(static_cast<uint8_t>(m.late_n | (m.wall ? 0x80 : 0)));
    for (int i = 0; i < m.late_n; ++i) { w.u16(m.late[i].id); w.u8(m.late[i].by); }
    return w.size();
}
inline bool decode(FireMsg& m, Reader& r) {
    m.token = r.u32(); m.view_time = r.u64();
    m.origin.x = r.f32(); m.origin.y = r.f32(); m.origin.z = r.f32(); m.dir.x = r.f32(); m.dir.y = r.f32(); m.dir.z = r.f32(); m.reach_cm = r.u16(); m.weapon = r.u32();
    const uint8_t n = r.u8();
    m.wall = (n & 0x80) != 0; m.late_n = n & 0x7F;
    if (!r.ok() || m.late_n > 4 || (m.wall && !m.reach_cm)) return false;
    for (int i = 0; i < m.late_n; ++i) { m.late[i].id = r.u16(); m.late[i].by = r.u8(); }
    return r.ok() && r.left() == 0 && m.reach_cm <= 40000;
}

inline bool world_pos(Vec3 p) {
    return p.finite() && std::fabs(p.x) <= kWorldXY && std::fabs(p.y) <= kWorldXY && std::fabs(p.z) <= kWorldZ;
}
inline bool valid_shot(const Shot& s) {
    if (s.shooter >= kEntityBase || s.gen > 7 || !world_pos(s.origin) || !s.dir.finite()) return false;
    const float len2 = s.dir.length2();
    switch (s.kind) {
    case ShotKind::Bullet: return s.reach_dm >= 1 && s.reach_dm <= 4000 && len2 >= 0.96f && len2 <= 1.04f && !s.pid && !s.aux;
    case ShotKind::Flying: return !s.reach_dm && !s.aux && len2 <= 300.0f * 300.0f;
    case ShotKind::Ended: case ShotKind::Lost: return !s.reach_dm && !s.aux && len2 == 0;
    case ShotKind::Exploded: return !s.reach_dm && len2 == 0;
    }
    return false;
}
inline void put_shot_body(Writer& w, ShotKind kind, uint8_t pid, uint8_t aux, uint32_t weapon, Vec3 at, Vec3 dir) {
    w.u8(static_cast<uint8_t>(kind)); w.u8(pid); w.u8(aux); w.u32(weapon);
    w.i24(q_xy(at.x)); w.i24(q_xy(at.y)); w.i16(q_z(at.z));
    // A bullet's direction in ten-thousandths, a projectile's velocity in cm/s.
    if (kind == ShotKind::Bullet) { w.i16(static_cast<int16_t>(std::lround(dir.x * 10000.0f))); w.i16(static_cast<int16_t>(std::lround(dir.y * 10000.0f))); w.i16(static_cast<int16_t>(std::lround(dir.z * 10000.0f))); }
    else put_vel(w, dir);
}
inline bool get_shot_body(Reader& r, ShotKind& kind, uint8_t& pid, uint8_t& aux, uint32_t& weapon, Vec3& at, Vec3& dir) {
    const uint8_t k = r.u8(); pid = r.u8(); aux = r.u8(); weapon = r.u32();
    if (k > static_cast<uint8_t>(ShotKind::Lost)) return false;
    kind = static_cast<ShotKind>(k);
    at.x = static_cast<float>(r.i24()) / 100.0f; at.y = static_cast<float>(r.i24()) / 100.0f; at.z = r.i16() / 50.0f;
    if (kind == ShotKind::Bullet) { float x = r.i16() / 10000.0f, y = r.i16() / 10000.0f, z = r.i16() / 10000.0f; dir = {x, y, z}; }
    else dir = get_vel(r);
    return r.ok();
}
constexpr size_t kShotBody = 1 + 1 + 1 + 4 + 3 + 3 + 2 + 6;
// The end of a projectile out of a ShotEnd's text.
inline bool get_shot_end(const ReliableMsg& m, Shot& s) {
    Reader r(reinterpret_cast<const uint8_t*>(m.text.data()), m.text.size());
    s = {}; s.shooter = m.player; s.gen = static_cast<uint8_t>(m.other);
    return get_shot_body(r, s.kind, s.pid, s.aux, s.weapon, s.origin, s.dir) && !r.left() && is_end(s.kind) && s.pid && valid_shot(s);
}
inline size_t encode(const ShotsMsg& m, uint8_t* b, size_t cap) {
    if (m.count == 0 || m.count > kMaxShotsPerMsg) return 0;
    Writer w(b, cap); begin(w, Msg::Shots); w.u8(m.count);
    for (int i = 0; i < m.count; ++i) {
        const Shot& s = m.shots[i];
        if (!valid_shot(s)) return 0;
        w.u16(s.shooter); w.u8(s.gen);
        put_shot_body(w, s.kind, s.pid, s.aux, s.weapon, s.origin, s.dir); w.u16(s.reach_dm);
    }
    return w.size();
}
inline bool decode(ShotsMsg& m, Reader& r) {
    m.count = r.u8();
    if (!m.count || m.count > kMaxShotsPerMsg || r.left() != m.count * kShotSize) return false;
    for (int i = 0; i < m.count; ++i) {
        Shot& s = m.shots[i];
        s.shooter = r.u16(); s.gen = r.u8();
        if (!get_shot_body(r, s.kind, s.pid, s.aux, s.weapon, s.origin, s.dir)) return false;
        s.reach_dm = r.u16();
        if (!valid_shot(s)) return false;
    }
    return r.ok();
}

inline bool valid_projectile(const ProjectileMsg& m) {
    return m.seq && m.pid && m.kind != ShotKind::Bullet && world_pos(m.pos) && m.vel.finite() && m.vel.length2() <= 300.0f * 300.0f &&
           (m.kind == ShotKind::Flying || m.vel.length2() == 0) && (m.kind == ShotKind::Exploded || !m.aux);
}
inline size_t encode(const ProjectileMsg& m, uint16_t slot, uint8_t* b, size_t cap) {
    if (!valid_projectile(m)) return 0;
    Writer w(b, cap); begin_client(w, Msg::Projectile, slot); w.u32(m.token); w.u32(m.seq);
    w.f32(m.from.x); w.f32(m.from.y); w.f32(m.from.z); w.u16(m.age_ms);
    put_shot_body(w, m.kind, m.pid, m.aux, m.weapon, m.pos, m.vel);
    return w.size();
}
inline bool decode(ProjectileMsg& m, Reader& r) {
    m.token = r.u32(); m.seq = r.u32();
    m.from.x = r.f32(); m.from.y = r.f32(); m.from.z = r.f32(); m.age_ms = r.u16();
    return world_pos(m.from) && get_shot_body(r, m.kind, m.pid, m.aux, m.weapon, m.pos, m.vel) && !r.left() && valid_projectile(m);
}

// Printable UTF-8: no control characters (C0, DEL, C1), no overlong or surrogate forms, and
// none of the line breaks and direction overrides that could disguise a line on screen.
inline bool valid_text(std::string_view s) {
    for (size_t at = 0; at < s.size();) {
        unsigned c = static_cast<unsigned char>(s[at++]);
        if (c < 0x80) { if (c < 32 || c == 127) return false; continue; }
        const unsigned n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
        if (c < 0xC2 || c > 0xF4 || n > s.size() - at) return false;
        c &= 0x7F >> (n + 1);
        for (unsigned i = 0; i < n; ++i) {
            unsigned next = static_cast<unsigned char>(s[at++]);
            if ((next & 0xC0) != 0x80) return false;
            c = (c << 6) | (next & 63);
        }
        if (c < (n == 1 ? 0xA0u : n == 2 ? 0x800u : 0x10000u) || c > 0x10FFFF ||
            (c >= 0xD800 && c <= 0xDFFF) || c == 0x2028 || c == 0x2029 ||
            (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069)) return false;
    }
    return true;
}
// A world variable's name: like a player's name. Its value: printable text (valid_text) up to kMaxText.
// A server's password, the same wherever it is written: up to kMaxPassword bytes, no control
// characters, no space or tab at either end (an ini file is edited by hand, and such a space is
// not seen). tools/friend_pack.py keeps the same rule. Empty: none.
inline bool valid_password(std::string_view s) {
    const auto blank = [](char c) { return c == ' ' || c == '\t'; };
    if (s.empty()) return true;
    if (s.size() > kMaxPassword || blank(s.front()) || blank(s.back())) return false;
    for (char c : s) if (static_cast<unsigned char>(c) < 32 || c == 127) return false;
    return true;
}
constexpr const char* kPasswordRule = "a password is 1 to 128 bytes without control characters, and no space or tab at either end";
inline bool valid_value(std::string_view s) { return s.size() <= kMaxText && valid_text(s); }
// Chat: the same, with at least one non-space byte.
inline bool valid_chat(std::string_view s) {
    return !s.empty() && s.size() <= kMaxChat && s.find_first_not_of(' ') != std::string_view::npos && valid_text(s);
}
inline size_t encode(const ChatMsg& m, uint16_t slot, uint8_t* b, size_t cap) {
    if (!m.seq || !valid_chat(m.text)) return 0;
    Writer w(b, cap); begin_client(w, Msg::Chat, slot); w.u32(m.token); w.u32(m.seq); w.str(m.text);
    return w.size();
}
inline bool decode(ChatMsg& m, Reader& r) {
    m.token = r.u32(); m.seq = r.u32(); m.text = r.str_view(kMaxChat);
    return r.ok() && !r.left() && m.seq && valid_chat(m.text);
}

// C->S SetVar: the session's host proposes a world variable. Not acknowledged as such:
// the client asks again until the server's Var says the same.
inline size_t encode(const SetVarMsg& m, uint16_t slot, uint8_t* b, size_t cap) { Writer w(b, cap); begin_client(w, Msg::SetVar, slot); w.u32(m.token); w.str(m.key); w.str(m.value); return w.size(); }
inline bool decode(SetVarMsg& m, Reader& r) { m.token = r.u32(); m.key = r.str(kMaxName); m.value = r.str(kMaxText); return r.ok() && valid_name(m.key) && valid_value(m.value); }

inline size_t encode(const HarmMsg& m, uint16_t slot, uint8_t* b, size_t cap) { Writer w(b, cap); begin_client(w, Msg::Harm, slot); w.u32(m.token); w.u16(m.id); w.u8(m.gen); w.u16(m.total); w.u8(static_cast<uint8_t>(m.cause)); return w.size(); }
inline bool decode(HarmMsg& m, Reader& r) { m.token = r.u32(); m.id = r.u16(); m.gen = r.u8(); m.total = r.u16(); const uint8_t why = r.u8(); m.cause = static_cast<Cause>(why); return r.ok() && !r.left() && is_entity(m.id) && m.gen <= 7 && m.total != 0 && why <= static_cast<uint8_t>(Cause::Melee); }
inline size_t encode(const UseMsg& m, uint16_t slot, uint8_t* b, size_t cap) { Writer w(b, cap); begin_client(w, Msg::Use, slot); w.u32(m.token); w.u32(m.seq); w.u16(m.mark); w.u16(m.gen); return w.size(); }
inline bool decode(UseMsg& m, Reader& r) { m.token = r.u32(); m.seq = r.u32(); m.mark = r.u16(); m.gen = r.u16(); return r.ok() && !r.left() && m.seq && m.mark < kMaxMarks; }
inline size_t encode(const AnswerMsg& m, uint8_t* b, size_t cap) { Writer w(b, cap); begin(w, Msg::Answer); w.u8(static_cast<uint8_t>(m.what)); w.u32(m.seq); w.u8(m.result); return w.size(); }
inline bool decode(AnswerMsg& m, Reader& r) {
    const uint8_t what = r.u8(); m.what = static_cast<Answered>(what); m.seq = r.u32(); m.result = r.u8();
    return r.ok() && !r.left() && m.seq && (what == 1 ? m.result <= static_cast<uint8_t>(UseEnd::Refused) : what == 2 && m.result <= 1);
}
inline size_t encode(const LookMsg& m, uint8_t* b, size_t cap) {
    Writer w(b, cap); begin(w, Msg::Look); w.u32(m.id);
    w.f32(m.from.x); w.f32(m.from.y); w.f32(m.from.z); w.f32(m.to.x); w.f32(m.to.y); w.f32(m.to.z); w.u8(m.body);
    return w.size();
}
inline bool decode(LookMsg& m, Reader& r) {
    m.id = r.u32(); m.from.x = r.f32(); m.from.y = r.f32(); m.from.z = r.f32(); m.to.x = r.f32(); m.to.y = r.f32(); m.to.z = r.f32();
    const uint8_t body = r.u8(); m.body = body != 0;
    return r.ok() && !r.left() && m.id && body <= 1 && world_pos(m.from) && world_pos(m.to);
}
inline size_t encode(const SawMsg& m, uint16_t slot, uint8_t* b, size_t cap) { Writer w(b, cap); begin_client(w, Msg::Saw, slot); w.u32(m.token); w.u32(m.id); w.u8(static_cast<uint8_t>(m.saw)); return w.size(); }
inline bool decode(SawMsg& m, Reader& r) { m.token = r.u32(); m.id = r.u32(); const uint8_t saw = r.u8(); m.saw = static_cast<Sight>(saw); return r.ok() && !r.left() && m.id && saw <= 2; }

inline bool valid_mission(const MissionMsg& m) {
    return m.seq && (m.state & 7) <= static_cast<uint8_t>(MissionSt::Over) && !(m.state & ~(7 | kMissionCut)) &&
           m.name.size() <= kMaxName && valid_value(m.name) && valid_value(m.goal);
}
inline size_t encode(const MissionMsg& m, uint16_t slot, uint8_t* b, size_t cap) {
    if (!valid_mission(m)) return 0;
    Writer w(b, cap); begin_client(w, Msg::Mission, slot); w.u32(m.token); w.u32(m.seq); w.u8(m.state); w.u8(m.stage); w.str(m.name); w.str(m.goal);
    return w.size();
}
inline bool decode(MissionMsg& m, Reader& r) {
    m.token = r.u32(); m.seq = r.u32(); m.state = r.u8(); m.stage = r.u8(); m.name = r.str(kMaxName); m.goal = r.str(kMaxText);
    return r.ok() && !r.left() && valid_mission(m);
}

inline size_t encode_token(Msg t, uint32_t token, uint8_t* b, size_t cap) { Writer w(b, cap); begin(w, t); w.u32(token); return w.size(); }
// S->C Reject (in place of Welcome): why, and in a script's own words if it gave any.
inline size_t encode_reject(Refusal why, std::string_view text, uint8_t* b, size_t cap) { Writer w(b, cap); begin(w, Msg::Reject); w.u8(static_cast<uint8_t>(why)); w.str(text.substr(0, kMaxText)); return w.size(); }
// S->C Disconnect: the token and why.
inline size_t encode_bye(uint32_t token, Bye why, uint8_t* b, size_t cap) { Writer w(b, cap); begin(w, Msg::Disconnect); w.u32(token); w.u8(static_cast<uint8_t>(why)); return w.size(); }
// A session only moves to a new address once that address has answered a PathCheck:
//   S->C PathCheck{token, check}   C->S PathReply{token, check}
inline size_t encode_path_check(uint32_t token, uint64_t check, uint8_t* b, size_t cap) { Writer w(b, cap); begin(w, Msg::PathCheck); w.u32(token); w.u64(check); return w.size(); }
inline size_t encode(const ReadyMsg& m, uint16_t slot, uint8_t* b, size_t cap) {
    Writer w(b, cap); begin_client(w, Msg::Ready, slot); w.u32(m.token); w.u32(m.seq);
    w.u8(static_cast<uint8_t>(static_cast<uint8_t>(m.r.kind) | (m.r.off ? 128 : 0)));
    w.u32(m.r.build); w.u32(m.r.on); w.u32(m.r.can); w.u32(m.r.lost); w.u32(m.r.proven); w.u16(m.r.faults); w.u64(m.r.last_fault);
    return w.size();
}
inline bool decode(ReadyMsg& m, Reader& r) {
    m.token = r.u32(); m.seq = r.u32();
    const uint8_t k = r.u8();
    m.r.kind = static_cast<ClientKind>(k & 127); m.r.off = (k & 128) != 0;
    m.r.build = r.u32(); m.r.on = r.u32(); m.r.can = r.u32(); m.r.lost = r.u32(); m.r.proven = r.u32(); m.r.faults = r.u16(); m.r.last_fault = r.u64();
    return r.ok() && !r.left() && (k & 127) >= 1 && (k & 127) <= 2 && !((m.r.on | m.r.can | m.r.lost | m.r.proven) & ~kAbleAll);
}
inline size_t encode_path_reply(uint16_t slot, uint32_t token, uint64_t check, uint8_t* b, size_t cap) { Writer w(b, cap); begin_client(w, Msg::PathReply, slot); w.u32(token); w.u64(check); return w.size(); }
inline size_t encode_client_token(Msg t, uint16_t slot, uint32_t token, uint8_t* b, size_t cap) { Writer w(b, cap); begin_client(w, t, slot); w.u32(token); return w.size(); }

} // namespace mp
