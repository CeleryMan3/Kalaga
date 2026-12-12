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
constexpr uint8_t kProtocol = 8;
constexpr uint8_t kVersionReply = 0x7F;
constexpr size_t kMaxDatagram = 1200; // conservative: fits VPN encapsulation
constexpr size_t kMaxName = 20;
constexpr size_t kMaxText = 120; // a line of text from the server, or a world variable's value
constexpr size_t kHelloSize = 64; // padded so the Challenge reply is never larger than the request

enum class Msg : uint8_t { Hello = 1, Challenge, Connect, Welcome, State, Snapshot, Reliable, Disconnect, Reject, Fire, Entities, PathCheck, PathReply, SetVar, Harm, Shots, Chat, Projectile };
constexpr uint8_t kLastMsg = static_cast<uint8_t>(Msg::Projectile);
// Hit: `other` shot `player`, whose health is now `value`. Text: a line for the player to read.
// Var: the world variable `name` is now `text` (the time of day, the weather, whatever a script keeps).
// Harm (to the owner only): the ped at the owner's index `player` lost `value` health in another
// player's game (kHarmKill: it was killed there); `other` is harm_who(attacker, the owner's gen).
// ChatResult (to the sender only): what became of its Chat number `other` (the low 16 bits): `value` is a ChatEnd.
enum class RelKind : uint8_t { PlayerJoined = 1, PlayerLeft = 2, Hit = 3, Text = 4, Var = 5, Harm = 6, ChatResult = 7 };
constexpr uint8_t kLastRel = static_cast<uint8_t>(RelKind::ChatResult);
enum class ChatEnd : uint8_t { Sent = 0, TooFast = 1, Refused = 2, NoAnswer = 3 }; // NoAnswer: never sent, the client's own verdict
constexpr uint8_t kHarmKill = 255;
constexpr uint16_t kHarmKilled = 0xFFFF; // in a Harm message's total
inline uint16_t harm_who(int attacker, uint8_t owner_gen) { return static_cast<uint16_t>((attacker & 0x0FFF) | ((owner_gen & 15) << 12)); }
// Why the server ended a session.
enum class Bye : uint8_t { Gone = 0, Kicked = 1, Banned = 2, Closing = 3 };
// kFlagTeleport: this state is a jump, not motion (fast travel, a loaded save).
// kFlagMeta and kFlagGone exist only in snapshot records: a description follows / the entity is no more.
// The top three bits of a record's flags are the generation of whatever holds that id.
// kFlagDead: from a client, its game says the player is dead; in a snapshot, the server says so.
enum : uint8_t { kFlagVehicle = 1, kFlagTeleport = 2, kFlagMeta = 4, kFlagGone = 8, kFlagDead = 16 };
constexpr uint8_t kFlagsFromClient = kFlagVehicle | kFlagTeleport | kFlagDead;
constexpr uint8_t kFlagsOfEntity = kFlagVehicle | kFlagTeleport;
constexpr uint8_t kFlagsOfOwned = kFlagTeleport | kFlagDead; // what a client may say of a thing it owns
constexpr uint8_t kFlagsInRecord = kFlagVehicle | kFlagTeleport | kFlagGone | kFlagDead;
enum class Kind : uint8_t { Player = 0, Ped = 1, Vehicle = 2 };

// Ids: players are their slot; what a player owns is kEntityBase + slot * kMaxOwned + its own index.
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
inline bool is_entity(uint16_t id) { return id >= kEntityBase; }
inline uint16_t entity_id(int owner, int k) { return static_cast<uint16_t>(kEntityBase + owner * kMaxOwned + k); }
inline int owner_of(uint16_t id) { return (id - kEntityBase) / kMaxOwned; }
inline int index_of(uint16_t id) { return (id - kEntityBase) % kMaxOwned; }
inline bool is_parked(uint16_t id) { return is_entity(id) && index_of(id) == kParkedK; }
inline bool is_mission(uint16_t id) { return is_entity(id) && index_of(id) >= kMissionK0 && index_of(id) < kParkedK; }

// Ped bits travel together. Aim is yaw from +Y and pitch in degrees, only when aiming.
enum : uint8_t { kPedAim = 1, kPedRagdoll = 2, kPedCover = 4, kPedArmed = 8 };
enum : uint8_t { kCarEngine = 1, kCarLights = 2, kCarSiren = 4, kCarHorn = 8, kCarDoors = 16 };
constexpr uint8_t kDoorMask = 63; // up to four side doors, hood and trunk
struct Detail {
    uint8_t ped = 0, yaw = 0;
    int8_t pitch = 0;
    uint8_t known = 0, on = 0, open = 0; // which car switches this game can read, which are on, which doors are open
    bool operator==(const Detail&) const = default;
};
enum : uint8_t { kLookPaint = 1, kLookHealth = 2, kLookBroken = 4 };
struct VehicleLook {
    uint8_t known = 0, broken = 0;
    uint32_t primary = 0, secondary = 0;
    uint16_t health = 0;
    bool operator==(const VehicleLook&) const = default;
};

// What a thing is, as far as another game needs to know to draw it. Sent with the first
// record of an id, on every change, and every 2 s.
//   Player:  model = the ped, model2 = the vehicle it sits in (0: on foot),
//            link = the player whose vehicle that is (kNoLink: its own), seat = which seat.
//   Vehicle: model = the vehicle, model2 = its driver's ped (0: empty).
//   Ped:     model = the ped.
struct Meta {
    uint64_t model = 0, model2 = 0;
    uint16_t link = kNoLink;
    uint8_t seat = 0;
    Kind kind = Kind::Player;
    VehicleLook look;
    bool operator==(const Meta&) const = default;
};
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
    uint16_t rel_ack = 0;     // highest reliable message received in order
    Vec3 pos, vel;
    float heading = 0;
    uint8_t flags = 0;
    Meta meta; // kind is not sent: a State is a player
    bool has_detail = false;
    Detail detail;
};
struct SnapshotHeader {
    uint32_t seq = 0;
    uint64_t server_time = 0;      // at send
    uint64_t echo_client_time = 0; // the newest State.client_time from this client (0: none)
    uint32_t hold_us = 0;          // how long the server held that State before this reply
    uint32_t ack_seq = 0;
    uint8_t health = 0;            // this client's health as the server keeps it, 0..100 (0: dead)
    uint8_t you = 0;               // kYouAuthority: this client's game is the one that populates its street
    uint8_t life = 0;              // changes on respawn
    uint8_t count = 0;
};
// kYouHost: this client is the session's host (the lowest slot): its game's time and weather are everyone's.
enum : uint8_t { kYouAuthority = 1, kYouHost = 2 };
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
struct ReliableMsg { uint16_t id = 0; RelKind kind = RelKind::PlayerJoined; uint16_t player = 0; std::string name; uint16_t other = 0; uint8_t value = 0; std::string text; uint8_t damage = 0, life = 0; };
struct SetVarMsg { uint32_t token = 0; std::string key, value; };
// What this client's game has done, in all, to the ped `id` (generation `gen` as its records
// say): health taken, or kHarmKilled. A running total, so a repeat or a lost copy does no harm.
struct HarmMsg { uint32_t token = 0; uint16_t id = 0; uint8_t gen = 0; uint16_t total = 0; };
struct FireMsg {
    uint32_t token = 0;
    uint64_t view_time = 0; // server time of the picture the shooter aimed at
    Vec3 origin, dir;
    uint16_t reach_dm = 0; // decimetres to what the bullet hit in the shooter's game (0: it did not look)
};

constexpr size_t kMaxChat = kMaxText - kMaxName - 2; // room in Text for the name and ": "
struct ChatMsg { uint32_t token = 0, seq = 0; std::string_view text; };
struct Shot {
    uint16_t shooter = 0;
    uint8_t gen = 0;
    Vec3 origin, dir;
    uint16_t reach_dm = 0; // decimetres; zero is a cosmetic projectile position (no ray)
};
constexpr size_t kShotSize = 19;
constexpr int kMaxShotsPerMsg = 60;
static_assert(kPrefix + 1 + kMaxShotsPerMsg * kShotSize + kSealOverhead <= kMaxDatagram);
struct ShotsMsg { uint8_t count = 0; Shot shots[kMaxShotsPerMsg]; };
struct ProjectileMsg { uint32_t token = 0, seq = 0; Vec3 pos; };

constexpr size_t kSnapshotHeaderSize = 4 + 4 + 8 + 8 + 4 + 4 + 1 + 1 + 1 + 1;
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
inline size_t detail_size(const Detail& d) {
    return 1u + ((d.ped & kPedAim) ? 2u : 0u) + (d.known ? 2u : 0u) + ((d.known & kCarDoors) ? 1u : 0u);
}
inline void put_detail(Writer& w, const Detail& d) {
    w.u8(static_cast<uint8_t>(d.ped | (d.known ? 16 : 0)));
    if (d.ped & kPedAim) { w.u8(d.yaw); w.u8(static_cast<uint8_t>(d.pitch)); }
    if (d.known) {
        w.u8(d.known); w.u8(d.on);
        if (d.known & kCarDoors) w.u8(d.open);
    }
}
inline bool get_detail(Reader& r, Detail& d) {
    uint8_t bits = r.u8();
    if (bits & ~31) return false;
    d = {};
    d.ped = bits & 15;
    if (d.ped & kPedAim) {
        d.yaw = r.u8(); d.pitch = static_cast<int8_t>(r.u8());
        if (d.pitch < -90 || d.pitch > 90) return false;
    }
    if (bits & 16) {
        d.known = r.u8(); d.on = r.u8();
        if (!d.known || (d.known & ~31) || (d.on & ~(d.known & 15))) return false;
        if (d.known & kCarDoors) { d.open = r.u8(); if (d.open & ~kDoorMask) return false; }
    }
    return r.ok();
}
inline size_t look_size(const VehicleLook& v) {
    return 1u + ((v.known & kLookPaint) ? 8u : 0u) + ((v.known & kLookHealth) ? 2u : 0u) + ((v.known & kLookBroken) ? 1u : 0u);
}
inline void put_look(Writer& w, const VehicleLook& v) {
    w.u8(v.known);
    if (v.known & kLookPaint) { w.u32(v.primary); w.u32(v.secondary); }
    if (v.known & kLookHealth) w.u16(v.health);
    if (v.known & kLookBroken) w.u8(v.broken);
}
inline bool get_look(Reader& r, VehicleLook& v) {
    v = {};
    v.known = r.u8();
    if (v.known & ~7) return false;
    if (v.known & kLookPaint) { v.primary = r.u32(); v.secondary = r.u32(); if (!(v.primary || v.secondary)) return false; }
    if (v.known & kLookHealth) { v.health = r.u16(); if (v.health > 1000) return false; }
    if (v.known & kLookBroken) { v.broken = r.u8(); if (v.broken & ~kDoorMask) return false; }
    return r.ok();
}
inline void put_meta(Writer& w, const Meta& m) {
    w.u64(m.model); w.u64(m.model2); w.u16(m.link); w.u8(m.seat);
    w.u8(static_cast<uint8_t>(static_cast<uint8_t>(m.kind) | (m.look.known ? 128 : 0)));
    if (m.look.known) put_look(w, m.look);
}
inline bool get_meta(Reader& r, Meta& m) {
    m.model = r.u64(); m.model2 = r.u64(); m.link = r.u16(); m.seat = r.u8();
    uint8_t k = r.u8();
    if (!r.ok() || (k & 127) > static_cast<uint8_t>(Kind::Vehicle)) return false;
    m.kind = static_cast<Kind>(k & 127);
    m.look = {};
    return !(k & 128) || ((m.kind == Kind::Vehicle || (m.kind == Kind::Player && m.model2)) && get_look(r, m.look) && m.look.known);
}

// The sealed client messages: after the header and the slot (begin_client), the rest.
inline size_t encode(const StateMsg& m, uint16_t slot, uint8_t* b, size_t cap) {
    Writer w(b, cap); begin_client(w, Msg::State, slot);
    w.u32(m.token); w.u32(m.seq); w.u64(m.client_time); w.u64(m.sample_time); w.u16(m.rel_ack);
    w.f32(m.pos.x); w.f32(m.pos.y); w.f32(m.pos.z); put_vel(w, m.vel); w.u16(move_heading(m.heading, m.has_detail)); w.u8(m.flags);
    w.u64(m.meta.model); w.u64(m.meta.model2); w.u16(m.meta.link); w.u8(m.meta.seat);
    if (m.has_detail) { put_detail(w, m.detail); put_look(w, m.meta.look); }
    return w.size();
}
inline bool decode(StateMsg& m, Reader& r) {
    m.token = r.u32(); m.seq = r.u32(); m.client_time = r.u64(); m.sample_time = r.u64(); m.rel_ack = r.u16();
    m.pos.x = r.f32(); m.pos.y = r.f32(); m.pos.z = r.f32(); m.vel = get_vel(r); m.heading = read_heading(r, m.has_detail); m.flags = r.u8();
    m.meta.model = r.u64(); m.meta.model2 = r.u64(); m.meta.link = r.u16(); m.meta.seat = r.u8(); m.meta.kind = Kind::Player;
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

inline void encode(const SnapshotHeader& h, Writer& w) {
    begin(w, Msg::Snapshot);
    w.u32(h.seq); w.u64(h.server_time); w.u64(h.echo_client_time); w.u32(h.hold_us); w.u32(h.ack_seq); w.u8(h.health); w.u8(h.you); w.u8(h.life); w.u8(h.count);
}
constexpr size_t kSnapshotCountOffset = kSnapshotHeaderSize - 1;
inline bool decode(SnapshotHeader& h, Reader& r) {
    h.seq = r.u32(); h.server_time = r.u64(); h.echo_client_time = r.u64(); h.hold_us = r.u32(); h.ack_seq = r.u32(); h.health = r.u8(); h.you = r.u8(); h.life = r.u8(); h.count = r.u8();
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

inline size_t encode_reliable(uint16_t id, RelKind kind, uint16_t player, std::string_view name, uint16_t other,
                              uint8_t value, std::string_view text, uint8_t damage, uint8_t life, uint8_t* b, size_t cap) {
    Writer w(b, cap); begin(w, Msg::Reliable); w.u16(id); w.u8(static_cast<uint8_t>(kind)); w.u16(player);
    w.u16(other); w.u8(value); w.str(name); w.str(text);
    if (kind == RelKind::Hit) { w.u8(damage); w.u8(life); }
    return w.size();
}
inline size_t encode(const ReliableMsg& m, uint8_t* b, size_t cap) {
    return encode_reliable(m.id, m.kind, m.player, m.name, m.other, m.value, m.text, m.damage, m.life, b, cap);
}
inline bool decode(ReliableMsg& m, Reader& r) {
    m.id = r.u16(); uint8_t k = r.u8(); m.player = r.u16(); m.other = r.u16(); m.value = r.u8(); m.name = r.str(kMaxName); m.text = r.str(kMaxText);
    if (!r.ok() || k < 1 || k > kLastRel) return false;
    m.kind = static_cast<RelKind>(k);
    m.damage = m.life = 0;
    if (m.kind == RelKind::Hit) {
        m.damage = r.u8(); m.life = r.u8();
        if (m.player >= kEntityBase || m.other >= kEntityBase || m.value > 100 || m.damage > 100 - m.value) return false;
    }
    return r.ok() && !r.left();
}

inline size_t encode(const FireMsg& m, uint16_t slot, uint8_t* b, size_t cap) {
    Writer w(b, cap); begin_client(w, Msg::Fire, slot); w.u32(m.token); w.u64(m.view_time);
    w.f32(m.origin.x); w.f32(m.origin.y); w.f32(m.origin.z); w.f32(m.dir.x); w.f32(m.dir.y); w.f32(m.dir.z); w.u16(m.reach_dm);
    return w.size();
}
inline bool decode(FireMsg& m, Reader& r) {
    m.token = r.u32(); m.view_time = r.u64();
    m.origin.x = r.f32(); m.origin.y = r.f32(); m.origin.z = r.f32(); m.dir.x = r.f32(); m.dir.y = r.f32(); m.dir.z = r.f32(); m.reach_dm = r.u16();
    return r.ok() && r.left() == 0 && m.reach_dm <= 4000;
}

inline bool world_pos(Vec3 p) {
    return p.finite() && std::fabs(p.x) <= kWorldXY && std::fabs(p.y) <= kWorldXY && std::fabs(p.z) <= kWorldZ;
}
inline bool valid_shot(const Shot& s) {
    const float len2 = s.dir.length2();
    return s.shooter < kEntityBase && s.gen <= 7 && world_pos(s.origin) && s.reach_dm <= 4000 &&
           (s.reach_dm ? len2 >= 0.96f && len2 <= 1.04f : len2 == 0);
}
inline size_t encode(const ShotsMsg& m, uint8_t* b, size_t cap) {
    if (m.count == 0 || m.count > kMaxShotsPerMsg) return 0;
    Writer w(b, cap); begin(w, Msg::Shots); w.u8(m.count);
    for (int i = 0; i < m.count; ++i) {
        const Shot& s = m.shots[i];
        if (!valid_shot(s)) return 0;
        w.u16(s.shooter); w.u8(s.gen);
        w.i24(q_xy(s.origin.x)); w.i24(q_xy(s.origin.y)); w.i16(q_z(s.origin.z));
        put_vel(w, s.dir); w.u16(s.reach_dm);
    }
    return w.size();
}
inline bool decode(ShotsMsg& m, Reader& r) {
    m.count = r.u8();
    if (!m.count || m.count > kMaxShotsPerMsg || r.left() != m.count * kShotSize) return false;
    for (int i = 0; i < m.count; ++i) {
        Shot& s = m.shots[i];
        s.shooter = r.u16(); s.gen = r.u8();
        s.origin.x = static_cast<float>(r.i24()) / 100.0f; s.origin.y = static_cast<float>(r.i24()) / 100.0f; s.origin.z = r.i16() / 50.0f;
        s.dir = get_vel(r); s.reach_dm = r.u16();
        if (!valid_shot(s)) return false;
    }
    return r.ok();
}

inline size_t encode(const ProjectileMsg& m, uint16_t slot, uint8_t* b, size_t cap) {
    if (!m.seq || !world_pos(m.pos)) return 0;
    Writer w(b, cap); begin_client(w, Msg::Projectile, slot); w.u32(m.token); w.u32(m.seq);
    w.i24(q_xy(m.pos.x)); w.i24(q_xy(m.pos.y)); w.i16(q_z(m.pos.z));
    return w.size();
}
inline bool decode(ProjectileMsg& m, Reader& r) {
    m.token = r.u32(); m.seq = r.u32();
    m.pos.x = static_cast<float>(r.i24()) / 100.0f; m.pos.y = static_cast<float>(r.i24()) / 100.0f; m.pos.z = r.i16() / 50.0f;
    return r.ok() && !r.left() && m.seq && world_pos(m.pos);
}

// A world variable's name: like a player's name. Its value: any printable text up to kMaxText.
inline bool valid_value(const std::string& s) {
    return s.size() <= kMaxText && std::all_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) >= 32 && c != 127; });
}
// Chat accepts printable UTF-8 and at least one non-space byte.
inline bool valid_chat(std::string_view s) {
    if (s.empty() || s.size() > kMaxChat || s.find_first_not_of(' ') == std::string::npos) return false;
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

inline size_t encode(const HarmMsg& m, uint16_t slot, uint8_t* b, size_t cap) { Writer w(b, cap); begin_client(w, Msg::Harm, slot); w.u32(m.token); w.u16(m.id); w.u8(m.gen); w.u16(m.total); return w.size(); }
inline bool decode(HarmMsg& m, Reader& r) { m.token = r.u32(); m.id = r.u16(); m.gen = r.u8(); m.total = r.u16(); return r.ok() && is_entity(m.id) && m.gen <= 7 && m.total != 0; }

inline size_t encode_token(Msg t, uint32_t token, uint8_t* b, size_t cap) { Writer w(b, cap); begin(w, t); w.u32(token); return w.size(); }
// S->C Disconnect: the token and why.
inline size_t encode_bye(uint32_t token, Bye why, uint8_t* b, size_t cap) { Writer w(b, cap); begin(w, Msg::Disconnect); w.u32(token); w.u8(static_cast<uint8_t>(why)); return w.size(); }
// A session only moves to a new address once that address has answered a PathCheck:
//   S->C PathCheck{token, check}   C->S PathReply{token, check}
inline size_t encode_path_check(uint32_t token, uint64_t check, uint8_t* b, size_t cap) { Writer w(b, cap); begin(w, Msg::PathCheck); w.u32(token); w.u64(check); return w.size(); }
inline size_t encode_path_reply(uint16_t slot, uint32_t token, uint64_t check, uint8_t* b, size_t cap) { Writer w(b, cap); begin_client(w, Msg::PathReply, slot); w.u32(token); w.u64(check); return w.size(); }
inline size_t encode_client_token(Msg t, uint16_t slot, uint32_t token, uint8_t* b, size_t cap) { Writer w(b, cap); begin_client(w, t, slot); w.u32(token); return w.size(); }

} // namespace mp
