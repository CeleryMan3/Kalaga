#include "server.hpp"

#include "messages.hpp"
#include "predictor.hpp"
#include "script.hpp"
#include "udp.hpp"
#include "world.hpp"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <chrono>
#include <charconv>
#include <cctype>
#include <cmath>
#include <array>
#include <bitset>
#include <deque>
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <map>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <thread>
#include <random>
#include <set>
#include <unordered_map>

namespace mp {

namespace {

uint64_t mix64(uint64_t x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

struct RelOut {
    uint16_t id, player, other, hp;
    RelKind kind;
    uint8_t value, damage, life, name_len, text_len;
    char name[kMaxName], text[kMaxText];
    bool sent;            // gone out at least once: its id is the client's to expect
    uint64_t deadline_us; // past this it is worth nothing (a hit marker): dropped if not sent yet (0: none)
};

// The usual queue fits in the client itself. A large join or an admin command
// can grow it; ordinary chat has a separate admission limit of 32 entries.
class RelQueue {
public:
    size_t size() const { return count_; }
    bool empty() const { return count_ == 0; }
    const RelOut& front() const { return (*this)[0]; }
    const RelOut& operator[](size_t i) const { return data()[(first_ + i) % cap()]; }
    RelOut& at(size_t i) { return const_cast<RelOut*>(data())[(first_ + i) % cap()]; }
    void truncate(size_t n) { if (n < count_) count_ = n; } // keeps the first n
    void pop_front() { first_ = (first_ + 1) % cap(); --count_; }
    void push_back(const RelOut& m) {
        if (count_ == cap()) {
            std::vector<RelOut> next(cap() * 2);
            for (size_t i = 0; i < count_; ++i) next[i] = (*this)[i];
            more_.swap(next);
            first_ = 0;
        }
        if (more_.empty()) base_[(first_ + count_) % base_.size()] = m;
        else more_[(first_ + count_) % more_.size()] = m;
        ++count_;
    }

private:
    const RelOut* data() const { return more_.empty() ? base_.data() : more_.data(); }
    size_t cap() const { return more_.empty() ? base_.size() : more_.size(); }
    std::array<RelOut, 32> base_{};
    std::vector<RelOut> more_;
    size_t first_ = 0, count_ = 0;
};

// An address without its port, as text.
std::string ip_text(const Addr& a) {
    char b[INET6_ADDRSTRLEN] = "";
    if (a.v4()) inet_ntop(AF_INET, a.ip + 12, b, sizeof b); else inet_ntop(AF_INET6, a.ip, b, sizeof b);
    return b;
}
// What one subscriber holds: an IPv4 address, or an IPv6 /64 (one home gets a whole /64, and
// can take any address in it). Limits, kicks and bans are kept by this.
std::string group_text(const Addr& a) {
    if (a.v4()) return ip_text(a);
    Addr g = a;
    std::memset(g.ip + 8, 0, 8);
    return ip_text(g) + "/64";
}
bool loopback(const Addr& a) {
    if (a.v4()) return a.ip[12] == 127;
    static const uint8_t one[16] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1};
    return std::memcmp(a.ip, one, 16) == 0;
}

float dot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }

// Does the segment p1..q1 pass within `radius` of the segment p2..q2? `s` is how far
// along the first segment (0..1) the closest point is. (Ericson, Real-Time Collision Detection.)
bool segments_within(Vec3 p1, Vec3 q1, Vec3 p2, Vec3 q2, float radius, float& s) {
    Vec3 d1 = q1 - p1, d2 = q2 - p2, r = p1 - p2;
    float a = dot(d1, d1), e = dot(d2, d2), f = dot(d2, r), t = 0;
    const float eps = 1e-8f;
    if (a <= eps && e <= eps) { s = 0; return r.length2() <= radius * radius; }
    if (a <= eps) { s = 0; t = std::clamp(f / e, 0.0f, 1.0f); }
    else {
        float c = dot(d1, r);
        if (e <= eps) { t = 0; s = std::clamp(-c / a, 0.0f, 1.0f); }
        else {
            float b = dot(d1, d2), denom = a * e - b * b;
            s = denom > eps ? std::clamp((b * f - c * e) / denom, 0.0f, 1.0f) : 0.0f;
            t = (b * s + f) / e;
            if (t < 0) { t = 0; s = std::clamp(-c / a, 0.0f, 1.0f); }
            else if (t > 1) { t = 1; s = std::clamp((b - c) / a, 0.0f, 1.0f); }
        }
    }
    return ((p1 + d1 * s) - (p2 + d2 * t)).length2() <= radius * radius;
}

// The ray from `o` along `d` (of length 1) against an upright capsule (the line a..b, a below b):
// `in` is how far it goes before it meets the capsule, `mid` how far to where it is nearest to
// the line. False if it does not meet it within `far_m`.
bool ray_meets(Vec3 o, Vec3 d, float far_m, Vec3 a, Vec3 b, float radius, float& in, float& mid) {
    float s = 0;
    if (!segments_within(o, o + d * far_m, a, b, radius, s)) return false;
    mid = s * far_m;
    auto inside = [&](float t) {
        const Vec3 p = o + d * t;
        return (p - Vec3{a.x, a.y, std::clamp(p.z, a.z, b.z)}).length2() <= radius * radius;
    };
    float out = 0;
    in = mid;
    if (inside(0)) { in = 0; return true; }
    for (int i = 0; i < 16; ++i) { const float half = (out + in) * 0.5f; (inside(half) ? in : out) = half; } // (how far it is off only falls up to `mid`)
    return true;
}

// The moving part of anything that is replicated: a player, or something a player owns.
struct Body {
    bool has_state = false;
    Vec3 pos, vel;
    float heading = 0;
    uint8_t flags = 0;
    uint8_t gen = 0;      // 0..7: changes whenever the id is held by something else
    uint32_t meta_ver = 0; // changes whenever `meta` does
    uint64_t sample_us = 0;
    Meta meta;
    Detail detail;
    uint64_t detail_us = 0, look_us = 0;
};

// What one viewer was last told about one target: the server predicts from it exactly
// as the viewer does, and sends again only when that prediction goes wrong.
struct View {
    MotionSample s;
    uint64_t sent_us = 0, meta_us = 0, seen_us = 0;
    float acc = 0;       // priority: grows while the target is due and not sent, so a full packet starves nothing
    bool valid = false;
    uint8_t confirm = 0; // a change is sent twice, so one lost packet does not leave the viewer stale
    uint8_t gen = 0, gone = 0;
    uint32_t meta_ver = 0;
    Detail detail;
    bool detail_used = false, detail_repeat = false, meta_repeat = false;
    // Players: the reliable message that introduces the target to this viewer. Nothing about
    // the target is sent until the viewer has acknowledged it: a record that got there first
    // would be thrown away, and its description with it.
    bool wait_intro = false;
    uint16_t intro = 0;
};

// What one viewer was told about the entities near it, by id. Open addressing over a flat
// array: this is looked up for every entity in range of every viewer on every tick, and a
// node-based map spent most of the tick chasing pointers.
class ViewMap {
public:
    bool empty() const { return n_ == 0; }
    size_t size() const { return n_; }
    void clear() { std::fill(keys_.begin(), keys_.end(), kNone); n_ = 0; }
    void reserve() { if (keys_.empty()) grow(); } // at the door, so a tick seldom has to
    View* find(uint16_t id) {
        if (!n_) return nullptr;
        for (size_t i = home(id);; i = (i + 1) & mask_) {
            if (keys_[i] == id) return &vals_[i];
            if (keys_[i] == kNone) return nullptr;
        }
    }
    View& operator[](uint16_t id) {
        if ((n_ + 1) * 2 > keys_.size()) grow();
        for (size_t i = home(id);; i = (i + 1) & mask_) {
            if (keys_[i] == id) return vals_[i];
            if (keys_[i] == kNone) { keys_[i] = id; vals_[i] = View{}; ++n_; return vals_[i]; }
        }
    }
    void erase(uint16_t id) {
        if (!n_) return;
        size_t i = home(id);
        while (keys_[i] != id) { if (keys_[i] == kNone) return; i = (i + 1) & mask_; }
        // Close the gap, so a probe never stops short of what lies past it.
        for (size_t j = (i + 1) & mask_; keys_[j] != kNone; j = (j + 1) & mask_) {
            const size_t h = home(keys_[j]);
            if (((j - h) & mask_) >= ((j - i) & mask_)) { keys_[i] = keys_[j]; vals_[i] = vals_[j]; i = j; }
        }
        keys_[i] = kNone;
        --n_;
    }
    // Drops what `stale` says of. (One moved into a place already passed is found next time.)
    template <class F> void sweep(F stale) {
        for (size_t i = 0; i < keys_.size(); ++i)
            while (keys_[i] != kNone && stale(vals_[i])) erase(keys_[i]);
    }

private:
    static constexpr uint16_t kNone = 0xFFFF; // no entity has this id (messages.hpp: kNoLink)
    size_t home(uint16_t id) const { return (static_cast<size_t>(id) * 0x9E37u >> 4) & mask_; }
    void grow() {
        std::vector<uint16_t> ok(keys_.empty() ? 512 : keys_.size() * 2, kNone);
        std::vector<View> ov(ok.size());
        ok.swap(keys_); ov.swap(vals_);
        mask_ = keys_.size() - 1; n_ = 0;
        for (size_t i = 0; i < ok.size(); ++i) if (ok[i] != kNone) (*this)[ok[i]] = ov[i];
    }
    std::vector<uint16_t> keys_;
    std::vector<View> vals_;
    size_t mask_ = 0, n_ = 0;
};

// Where something stood at the start of the tick: the grid holds these, so finding what is
// in range of a viewer reads one small array and not every body.
struct Spot { Vec3 pos; uint16_t id; uint8_t world; };
struct Cell { std::vector<Spot> spots; uint32_t idle = 0; };

enum class Pose : uint8_t { Standing, Covered, Lying, Seated }; // the body a shot can hit
struct Past { uint64_t t_us = 0; Vec3 pos, vel; bool jump = false; Pose pose = Pose::Standing; };
constexpr size_t kHistory = 64; // about a second of accepted states

// The last answers to what a client says until it is answered (a use key, a projectile's
// end): another copy of the same number gets the same answer and does nothing more.
struct Answers {
    struct One { uint32_t seq = 0; uint8_t result = 0; } last[16];
    uint8_t n = 0;
    uint32_t floor = 0; // the newest number let go: nothing up to it is new
    const One* find(uint32_t seq) const { for (const One& a : last) if (a.seq == seq) return &a; return nullptr; }
    bool past(uint32_t seq) const { return floor && static_cast<int32_t>(seq - floor) <= 0; }
    void put(uint32_t seq, uint8_t result) {
        One& a = last[n++ % 16];
        if (a.seq && (!floor || static_cast<int32_t>(a.seq - floor) > 0)) floor = a.seq;
        a = {seq, result};
    }
};

struct Client {
    bool active = false;
    Addr addr;
    uint32_t token = 0;
    uint64_t nonce = 0;
    std::string name;
    std::string ident;       // its own key, proven at Connect (hex; empty: it gave none)
    uint64_t last_recv_us = 0;
    Body b; // newest accepted state
    uint32_t last_seq = 0;
    // clock echo
    uint64_t echo_client_time = 0, echo_recv_us = 0;
    uint32_t snap_seq = 0;
    // reliable lanes, server to client (messages.hpp: lane_of)
    RelQueue rel[kLanes];
    uint16_t rel_next[kLanes] = {1, 1, 1}, rel_ack[kLanes] = {};
    uint64_t rel_sent_us[kLanes] = {};
    uint64_t rel_wait_us[kLanes] = {}; // since when the lane has waited for an ack that frees something
    // inbound rate limit
    uint64_t window_start_us = 0;
    uint32_t window_pkts = 0;
    uint64_t var_window_us = 0;
    int var_n = 0;
    bool choked = false;        // its reliable queue is full: it never acks
    uint64_t shield_us = 0, back_us = 0; // away: not hit since then (0: not this time); when it was last back
    bool parked_taken = false;  // another player drove off in the car it left: that entry is not heard again
    uint8_t parked_taken_gen = 0;   // kAnyGen: the one it had not listed yet, of parked_taken_model, until parked_taken_until_us
    uint64_t parked_taken_model = 0, parked_taken_until_us = 0;
    // Street cars of its game another player drove off in: those entries (index and generation)
    // are not heard again while its game goes on listing them (Given told it to let them go).
    struct Taken { bool on = false; uint8_t gen = 0; uint64_t seen_us = 0; };
    Taken taken[kParkedK]; // by index: each of them can have gone to someone
    // Per street index: the server time of the last hand-over of what it listed there. A list
    // sampled before it (a late packet) is not heard for that index: the epoch of the index.
    uint64_t k_not_before[kMaxOwned] = {};
    // The car it drives, and the one it last drove (its parked entry takes that id): ids the
    // server gave, which stay with the car whoever has it.
    uint16_t car_sid = kNoLink, left_sid = kNoLink;
    uint64_t car_model = 0, left_model = 0, left_until_us = 0;
    Body left_body;          // that car as it stood when its driver got out,
    uint8_t left_world = 0;  // and where
    uint16_t full_car = kNoLink; // the car it says it rides in, when there was no seat left for it
    Ready ready;                // what its game can do, as it says
    uint32_t ready_seq = 0;
    uint64_t ready_log_us = 0;
    uint64_t last_teleport_us = 0, last_fire_us = 0, last_chat_us = 0;
    uint64_t state_window_us = 0; int state_pkts = 0;
    struct Fired { uint64_t view = 0; Vec3 from, dir; } fired[4]; // the last shots taken: their second copies are known by these
    uint8_t fired_n = 0;
    uint32_t chat_seq = 0, projectile_seq = 0, mission_seq = 0;
    uint64_t projectile_us = 0, end_window_us = 0, mission_window_us = 0;
    int end_n = 0, mission_n = 0, ended_n = 0;
    struct Over { uint8_t pid = 0; uint32_t seq = 0; } ended[16]; // its projectiles that have ended, by which of its messages: each ends once
    Answers uses, ends;
    struct Flew { uint8_t pid = 0; Vec3 pos; uint64_t us = 0; } flew[8]; // those in the air: where each last was
    uint64_t blast_window_us = 0;
    int blast_n = 0;
    float move_budget = 5.0f; // metres this player may still move right now (see on_state)
    bool authority = false;   // its game populates the street around it (see tick)
    bool covered = false;       // another player's client fills the street where it is
    // Its game is not running frames (a loading screen): it keeps its place and its mission's
    // things, gives up the street, shoots nobody and, for a while, is not shot.
    bool away = false;
    uint64_t away_since_us = 0;
    uint8_t world = 0;        // which world it is in: it sees, and is seen by, only what is in the same one
    // Moved to another world, it is nowhere until its game says a state of the new epoch
    // (messages.hpp: wire_token): it is not shown, not hit, and does nothing.
    uint8_t epoch = 0;
    bool transit = false;
    uint8_t place_world = 0;  // the world `b.pos` is in (while it is on its way: the one it left)
    bool has_home = false, has_spawn = false;
    Vec3 home, spawn;         // its last place in world 0; where it was told at the door to start
    float home_heading = 0, spawn_heading = 0;
    uint64_t chat_missed = 0, chat_missed_log_us = 0; // lines of chat it was not sent: too many waited already
    uint64_t raw_window_us = 0; // packets from its own address, before any is opened
    uint32_t raw_n = 0;
    uint64_t use_us = 0, harm_window_us = 0, blast_us = 0, shot_us = 0; // shot_us: its last shot the server took
    int harm_n = 0;
    uint64_t look_window_us = 0; // how often its game is asked about walls
    int look_n = 0;
    Vec3 blast_pos;           // where its last explosion was: what it may say that explosion hurt
    uint64_t delay_us = 0;    // how long its packets take to get here, smoothed: taken as the way back too
    int owned_n = 0;
    size_t ask_bytes = 0;     // of questions about walls, since its last tick's sending: they count against the next
    size_t tick_bytes = 0;    // sent to it this tick, of every kind: one budget (see tick)
    // health (see ServerConfig)
    int health = 100;
    uint8_t life = 0;
    uint16_t hurt = 0; // what others took of its health in this life, in all (SnapshotHeader::hurt)
    bool dead = false, client_dead = false; // dead for everyone / its own game says it is
    bool died = false;                      // its own game has been dead in this death
    uint64_t knows_us = 0;                  // when it first said that it knows of this death (StateMsg::heard)
    uint64_t dead_until_us = 0, last_hit_us = 0, joined_us = 0, life_since_us = 0;
    // an address this session's packets started to come from, until it answers a PathCheck
    Addr path_addr;
    uint64_t path_check = 0, path_sent_us = 0;
    Session sess;
    // where this player was, for judging shots against the past
    Past hist[kHistory];
    size_t hist_n = 0;
};

// Something a client owns: a street pedestrian or vehicle of its game.
constexpr uint8_t kAnyGen = 0xFF;
struct Owned {
    bool active = false;
    uint8_t cgen = 0;
    uint16_t sid = kNoLink; // its id on the wire
    uint8_t world = 0;      // of what nobody owns; what a player owns is in that player's world
    std::string of;         // of a car nobody owns: the player who left it here
    int hp = -1;            // a ped's health, in its game's own points: the server's to keep (-1: its owner has not said)
    uint64_t seen_us = 0, born_us = 0, until_us = 0; // until_us: a car nobody owns is kept until then
    Body b;
    struct HarmTotal { uint32_t token = 0; uint16_t slot = kNoLink, total = 0; };
    HarmTotal harm[16];
    // What players' games did to it since the last tick, told to its owner once per tick.
    struct PendingHarm { bool on = false; uint8_t cgen = 0; bool kill = false; int taken = 0; int attacker = 0; bool waits = false; } ph;
};
struct Tomb { uint16_t id; uint8_t gen; uint64_t until_us; };
struct WorldTomb { uint16_t id; uint8_t gen, world; uint64_t until_us; }; // a player who left a world: gone for those in it
struct Cand { float prio; uint16_t id; uint8_t why; };

Pose pose_of(const Body& b) {
    return b.flags & kFlagVehicle ? Pose::Seated : b.detail.ped & kPedRagdoll ? Pose::Lying : b.detail.ped & kPedCover ? Pose::Covered : Pose::Standing;
}
// How it stood at a moment: as the last state before it said.
Pose pose_at(const Client& c, uint64_t t_us) {
    Pose p = pose_of(c.b);
    for (size_t i = 0, n = std::min(c.hist_n, kHistory); i < n; ++i) {
        const Past& h = c.hist[(c.hist_n - 1 - i) % kHistory];
        p = h.pose;
        if (h.t_us <= t_us) break;
    }
    return p;
}

bool position_at(const Client& c, uint64_t t_us, Vec3& pos) {
    if (t_us < c.life_since_us) return false;
    const Past *before = nullptr, *after = nullptr;
    const size_t n = std::min(c.hist_n, kHistory);
    // Start at the newest so a replacement sample at the same time wins.
    for (size_t i = 0; i < n; ++i) {
        const Past& h = c.hist[(c.hist_n - 1 - i) % kHistory];
        if (h.t_us <= t_us) { before = &h; break; }
        after = &h;
    }
    if (!before) return false; // this life had no position yet
    if (after && !after->jump) {
        float k = static_cast<float>(t_us - before->t_us) / static_cast<float>(after->t_us - before->t_us);
        pos = before->pos + (after->pos - before->pos) * k;
    } else {
        // The viewer carries the old position forward until the new sample, including
        // just before a jump. The space between the two ends of a jump was never occupied.
        pos = before->pos + before->vel * std::min(static_cast<float>(t_us - before->t_us) * 1e-6f, 0.25f);
    }
    return true;
}

} // namespace

struct Server::Impl final : ScriptApi {
    ServerConfig cfg;
    ServerStats stats;
    UdpSocket sock;
    uint8_t cookie_key[32] = {};
    bool cookie_ok = false; // the cookie key is random: without it anyone could make cookies
    std::mt19937_64 rng{std::random_device{}()};
    std::vector<Client> clients;
    std::unordered_map<Addr, int, AddrHash> by_addr;
    int player_count = 0, entity_count = 0;
    std::vector<uint8_t> slot_gen;                          // by slot: outlives the Client in it
    std::vector<Owned> owned;                               // [slot * kMaxOwned + k], then kMaxOrphans cars nobody owns
    // Ids of what is owned, given out by the server in turn so one is not used again for a
    // long time. by_sid: -1 free, >= 0 the index in `owned`, <= -2 held by player -(v + 2)
    // for the car it drives or has just left.
    std::vector<int32_t> by_sid;
    // A car's hand-overs: when it last changed hands and to whom. It does not change hands
    // again (to anyone else) for kMinHoldUs, so two players cannot tug it back and forth.
    struct Hand { uint64_t us = 0; int slot = -1; };
    std::vector<Hand> handed;
    static constexpr uint64_t kMinHoldUs = 1'500'000;
    bool may_take(uint16_t sid, int slot, uint64_t now) const {
        const Hand& h = handed[sid];
        return h.slot < 0 || h.slot == slot || now - std::min(now, h.us) >= kMinHoldUs;
    }
    void handed_to(uint16_t sid, int slot, uint64_t now) { handed[sid] = {now, slot}; }
    std::vector<uint8_t> sid_gen;
    uint16_t next_sid = kEntityBase;
    uint32_t meta_clock = 0; // what a place in `owned` holds next never repeats a version the viewers have seen there
    struct Mission {
        uint16_t serial = 0;
        int owner = -1; // -1: a script's
        uint32_t owner_token = 0;
        MissionSt state = MissionSt::None;
        uint8_t stage = 0;
        bool cut = false;
        std::string name, goal;
        uint64_t ended_us = 0, heard_us = 0; // heard_us: its owner last said anything of it
    };
    // One for each world, and one of a script's for all of them at once (the last): while that
    // one runs there is no other.
    static constexpr int kEverywhere = 256;
    std::array<Mission, kEverywhere + 1> missions;
    uint16_t mission_serial = 0;
    const Mission& mission_in(uint8_t w) const { // what a player in world `w` is shown
        const Mission& all = missions[kEverywhere];
        return all.state == MissionSt::Running || missions[w].state == MissionSt::None ? all : missions[w];
    }
    std::vector<Tomb> tombs;                                // entities removed in the last half second
    std::vector<WorldTomb> world_tombs;
    struct Signal { std::string value; uint64_t until_us = 0; int from = -1; }; // from: the player whose game said it (-1: a script or the admin)
    std::map<std::string, Signal> signals;                  // messages.hpp: signal_key
    struct Mark {
        MarkKind kind = MarkKind::None;
        uint8_t world = 0;
        Vec3 pos;
        float radius = 0;
        std::string label;
        int only = -1;            // shown to this player alone (-1: to everyone)
        uint32_t only_token = 0;
        uint16_t gen = 0;         // which setting this is: a use names the one the player saw
        std::vector<uint32_t> in; // an Area's: who is inside, by token
    };
    Mark marks[kMaxMarks];
    uint16_t mark_gen = 0;
    int areas = 0;            // how many of them are Areas
    std::vector<View> views;                                // players: [viewer * max + target]
    std::vector<ViewMap> eviews;                            // entities, by viewer: only those it has near
    std::unordered_map<uint64_t, Cell> grid;
    std::vector<Cand> eligible;
    Shot shots[128]; // accepted since the last tick
    uint8_t shot_world[sizeof shots / sizeof *shots] = {}; // the world each was fired in
    int shot_count = 0;
    uint64_t last_chat_us = 0;
    uint8_t buf[2048], out[2048];
    uint8_t sk[32] = {}, pk[32] = {};
    int kx_budget = 20; // key exchanges left this tick: they are the one costly thing a stranger can ask for
    uint64_t auth_window_us = 0;
    // Wrong-password Connects this second, by source IP: past 10 that IP waits out the second
    // (slows password guessing); the others can still join. Past 200 in all, everyone waits.
    int auth_fails = 0;
    std::unordered_map<uint64_t, int> auth_fails_by_ip;
    // admin, the saved world, scripts
    World world;
    bool world_dirty = false;
    std::unique_ptr<Script> script;
    std::string start_error;
    std::mutex cmd_mu;
    std::vector<std::string> cmds;              // from command(), any thread
    std::set<std::string> bans;                 // addresses as text
    std::unordered_map<std::string, uint64_t> kicked_until; // a kicked address is not let back in for a minute
    struct Kick { int slot; uint32_t token; bool ban; };
    std::vector<Kick> kicks;                    // asked for by a script: done at the end of the tick
    int host = -1;                              // whose game's time and weather are everyone's (elect_host)
    uint32_t host_token = 0;
    uint64_t host_ok_us = 0;                    // when its game last ran
    std::bitset<256> kept_worlds;               // a script says players may come back to these (world_keep)
    uint64_t started_us = now_us(), last_second_us = 0, last_save_us = 0;
    // By group_text: an IPv4 address, or an IPv6 /64.
    static uint64_t ip_key(const Addr& a) {
        uint64_t x, y = 0;
        std::memcpy(&x, a.ip, 8);
        if (a.v4()) std::memcpy(&y, a.ip + 8, 8);
        return mix64(x ^ mix64(y ^ (a.v4() ? 4 : 6)));
    }
    bool limited(const Addr& a) const { return cfg.limit_loopback || !loopback(a); }
    // Joins (ServerConfig::join_burst): per address group, a bucket that fills at one a second.
    struct JoinBucket { double tokens = 0; uint64_t at_us = 0; };
    std::unordered_map<uint64_t, JoinBucket> join_buckets;
    uint64_t joins_window_us = 0;
    int joins_n = 0;
    double join_tokens(uint64_t key, uint64_t now) {
        auto it = join_buckets.find(key);
        if (it == join_buckets.end()) return static_cast<double>(std::max(cfg.join_burst, 1));
        return std::min<double>(std::max(cfg.join_burst, 1), it->second.tokens + static_cast<double>(now - std::min(now, it->second.at_us)) * 1e-6);
    }
    void take_join(uint64_t key, uint64_t now) { join_buckets[key] = {join_tokens(key, now) - 1.0, now}; }
    // Connects that made a session, by their key and nonce, for as long as their cookie is good:
    // a recorded one played back makes nothing.
    // Its own client, from where it was, may say it again once that session has gone (its
    // Welcome may never have come); but it takes no name in use, and while the session it made
    // goes on (it moved to another address), nothing at all.
    // (slot -1: a script turned it away, and why: its repeats get the same answer.)
    struct SeenConnect { uint64_t until_us; Addr from; int slot; uint32_t token; std::string why; };
    std::unordered_map<uint64_t, SeenConnect> seen_connects;
    // How a player left, for a minute, by its key or (without one) its address group: coming
    // back under another name heals nothing either.
    struct Hurt { int health; uint64_t until_us; };
    std::unordered_map<std::string, Hurt> recent_hurt;
    std::string hurt_key(const Client& c) const { return !c.ident.empty() ? "id " + c.ident : limited(c.addr) ? "ip " + group_text(c.addr) : std::string(); }

    static uint64_t wall_us() {
        using namespace std::chrono;
        return static_cast<uint64_t>(duration_cast<microseconds>(system_clock::now().time_since_epoch()).count());
    }

    explicit Impl(ServerConfig c) : cfg(std::move(c)) {
        cfg.max_players = std::clamp(cfg.max_players, 1, 1000);
        cfg.tick_rate = std::clamp(cfg.tick_rate, 10, 240);
        cfg.interest_lookahead_s = std::isfinite(cfg.interest_lookahead_s) ? std::clamp(cfg.interest_lookahead_s, 0.0f, 5.0f) : 0.0f;
        cfg.max_street = std::clamp(cfg.max_street, 0, kMissionK0);
        const auto n = static_cast<size_t>(cfg.max_players);
        clients.resize(n);
        slot_gen.assign(n, 0);
        owned.resize(n * kMaxOwned + kMaxOrphans + kMaxThings);
        by_sid.assign(65536, -1);
        handed.assign(65536, Hand{});
        sid_gen.assign(65536, 0);
        views.assign(n * n, View{});
        eviews.resize(n);
        cookie_ok = random_bytes(cookie_key, sizeof cookie_key);
        eligible.reserve(n * (kMaxOwned + 1));
        stats.tick_us.reserve(1 << 16);
        stats.wall_us.reserve(kWallTimes); // (never grown in a tick)
    }

    // A cookie is good for 10 to 20 s: a recorded Connect cannot be played back later.
    static uint64_t bucket(uint64_t now) { return now / 10'000'000; }
    // Keyed: seeing cookies tells nothing about the key, so none can be made for another address.
    uint64_t cookie(const Addr& a, uint64_t nonce, uint64_t b) const {
        uint8_t in[16 + 8 + 8 + 8 + 8] = {};
        const uint64_t port = a.port, scope = a.scope;
        std::memcpy(in, a.ip, 16); std::memcpy(in + 16, &port, 8); std::memcpy(in + 24, &scope, 8); std::memcpy(in + 32, &nonce, 8); std::memcpy(in + 40, &b, 8);
        return keyed_hash64(cookie_key, in, sizeof in);
    }

    // Queued: everything goes out in batches (see run and drain).
    void send(const uint8_t* b, size_t n, const Addr& to) {
        if (n == 0) return;
        sock.queue(b, n, to);
        stats.pkts_out++;
        stats.bytes_out += n;
    }

    bool load_key() {
        if (!cfg.key_file.empty()) {
            if (FILE* f = std::fopen(cfg.key_file.c_str(), "rb")) {
                bool ok = std::fread(sk, 1, 32, f) == 32;
                std::fclose(f);
                if (!ok) return false;
                x25519_public(pk, sk);
                return true;
            }
        }
        if (!random_bytes(sk, 32)) return false;
        x25519_public(pk, sk);
        if (!cfg.key_file.empty()) {
            int fd = ::open(cfg.key_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600); // the secret key: owner only
            FILE* f = fd >= 0 ? ::fdopen(fd, "wb") : nullptr;
            if (!f) { if (fd >= 0) ::close(fd); return false; }
            bool ok = std::fwrite(sk, 1, 32, f) == 32;
            std::fclose(f);
            return ok;
        }
        return true;
    }

    void send_sealed(Client& c, const uint8_t* plain, size_t n) {
        const size_t k = seal(c.sess, true, plain, n, kPrefix, out, sizeof out);
        c.tick_bytes += k;
        send(out, k, c.addr);
    }
    void send_sealed_to(Client& c, const uint8_t* plain, size_t n, const Addr& to) { send(out, seal(c.sess, true, plain, n, kPrefix, out, sizeof out), to); }

    static bool lane_full(const Client& c, int lane) { return lane != kLaneSession && c.rel[lane].size() >= (lane == kLaneCombat ? 512u : 256u); }
    uint16_t queue_rel(Client& c, RelKind kind, uint16_t player, std::string_view name, uint16_t other = 0, uint8_t value = 0,
                       std::string_view text = {}, uint8_t damage = 0, uint8_t life = 0, uint16_t hp = 0) {
        const int lane = lane_of(kind);
        RelQueue& q = c.rel[lane];
        // A client is dropped for a queue it does not empty (tick: no ack for 30 s), not for one
        // the server filled: past a cap, combat and chat events are shed; the session lane holds
        // what must arrive and is only this long when something is badly wrong.
        if (lane_full(c, lane)) { stats.shed_events++; return c.rel_next[lane]; }
        if (q.size() >= 8192) { c.choked = true; return c.rel_next[lane]; }
        RelOut m{};
        m.id = c.rel_next[lane]++; m.player = player; m.other = other; m.hp = hp; m.kind = kind; m.value = value; m.damage = damage; m.life = life;
        if (kind == RelKind::Hit || kind == RelKind::ShotEnd) { // the marker carries when it happened (server ms, hex)
            const uint64_t t = now_us();
            char stamp[12];
            std::snprintf(stamp, sizeof stamp, "%08X", static_cast<unsigned>((t / 1000) & 0xFFFFFFFFu));
            // It is only what is shown: the damage itself is in every snapshot's header (`hurt`).
            m.deadline_us = t + kHitDeadlineUs;
            m.name_len = 8; std::memcpy(m.name, stamp, 8);
            name = {};
        }
        if (!name.empty()) {
            m.name_len = static_cast<uint8_t>(std::min(name.size(), kMaxName));
            std::memcpy(m.name, name.data(), m.name_len);
        }
        m.text_len = static_cast<uint8_t>(std::min(text.size(), kMaxText));
        if (m.text_len) std::memcpy(m.text, text.data(), m.text_len);
        if (q.empty()) { c.rel_sent_us[lane] = 0; c.rel_wait_us[lane] = now_us(); }
        q.push_back(m);
        return m.id;
    }
    // What has waited past its deadline and never gone out is dropped, and what comes after it
    // takes its number: the client never saw those ids, so its lane has no gap. (Not the
    // session lane: its ids are remembered elsewhere, for introductions.)
    static constexpr uint64_t kHitDeadlineUs = 1'000'000;
    void shed_expired(Client& c, int lane, uint64_t now) {
        RelQueue& q = c.rel[lane];
        size_t first = 0;
        while (first < q.size() && q[first].sent) ++first;
        size_t next = first;
        while (next < q.size() && (!q[next].deadline_us || now <= q[next].deadline_us)) ++next;
        if (next == q.size()) return;
        uint16_t id = q[next].id;
        // Compact the unsent suffix in the ring. Its prefix and storage need not move.
        for (size_t i = next; i < q.size(); ++i) {
            const RelOut& m = q[i];
            if (m.deadline_us && now > m.deadline_us) { stats.expired_events++; continue; }
            RelOut& keep = q.at(next++);
            keep = m;
            keep.id = id++;
        }
        q.truncate(next);
        c.rel_next[lane] = id;
        if (q.empty()) c.rel_sent_us[lane] = 0;
    }
    // The newest id that has gone out on a lane: what is sent is a prefix of the queue.
    static uint16_t last_sent(const Client& c, int lane) {
        const RelQueue& q = c.rel[lane];
        if (q.empty()) return static_cast<uint16_t>(c.rel_next[lane] - 1);
        size_t n = 0;
        while (n < q.size() && q[n].sent) ++n;
        return static_cast<uint16_t>(q.front().id + n - 1);
    }
    // Has `c` acknowledged the session-lane message `id`? (An empty queue means everything is
    // acknowledged: that holds even after the 16-bit numbers have gone round.)
    static bool introduced(const Client& c, uint16_t id) { return c.rel[kLaneSession].empty() || static_cast<int16_t>(c.rel_ack[kLaneSession] - id) >= 0; }

    // ---- ids of what is owned -----------------------------------------------------
    // After the players' own: kMaxOrphans cars nobody owns, then kMaxThings things a script put there.
    static constexpr int kMaxOrphans = 64, kMaxThings = 128;
    size_t orphan0() const { return static_cast<size_t>(cfg.max_players) * kMaxOwned; }
    size_t thing0() const { return orphan0() + kMaxOrphans; }
    int owner_at(size_t idx) const { return idx < orphan0() ? static_cast<int>(idx / kMaxOwned) : -1; }
    int k_at(size_t idx) const { return idx < orphan0() ? static_cast<int>(idx % kMaxOwned) : owned[idx].b.meta.k; }
    uint8_t world_at(size_t idx) const { return idx < orphan0() ? clients[idx / kMaxOwned].world : owned[idx].world; }
    uint16_t alloc_sid() {
        for (int tries = 0; tries < 65536; ++tries) {
            const uint16_t sid = next_sid;
            next_sid = next_sid >= 0xFFFE ? kEntityBase : static_cast<uint16_t>(next_sid + 1);
            if (by_sid[sid] == -1) { ++sid_gen[sid]; return sid; }
        }
        return kNoLink;
    }
    void free_sid(uint16_t sid) { if (is_entity(sid)) { by_sid[sid] = -1; handed[sid] = {}; } }
    static int32_t held_by(int slot) { return -(slot + 2); }

    View& view(int viewer, uint16_t id) {
        if (is_entity(id)) return eviews[static_cast<size_t>(viewer)][id];
        return views[static_cast<size_t>(viewer) * cfg.max_players + id];
    }
    const Body& body(uint16_t id) const { return is_entity(id) ? owned[static_cast<size_t>(by_sid[id])].b : clients[id].b; }

    // Takes the thing at `idx` off the list. Its id is freed and the viewers are told it is
    // gone, unless `keep_id`: then the id goes on (the caller says with whom) and nobody is told.
    void remove_at(size_t idx, uint64_t now, bool keep_id = false) {
        Owned& e = owned[idx];
        if (!e.active) return;
        if (!keep_id) { tombs.push_back({e.sid, e.b.gen, now + 500'000}); free_sid(e.sid); }
        e = Owned{};
        entity_count--;
        if (const int slot = owner_at(idx); slot >= 0) clients[static_cast<size_t>(slot)].owned_n--;
    }
    void remove_owned(int slot, int k, uint64_t now) { remove_at(static_cast<size_t>(slot) * kMaxOwned + static_cast<size_t>(k), now); }
    // A car that stays when its owner has gone: the server keeps it where it stands, under
    // the id it had, until someone drives off in it or its time is up.
    void orphan(uint16_t sid, const Body& from, uint64_t model, uint64_t now, uint8_t in_world, const std::string& of = {}) {
        if (!is_entity(sid)) return;
        if (cfg.orphan_car_s <= 0 || !model) { tombs.push_back({sid, static_cast<uint8_t>(sid_gen[sid] & 7), now + 500'000}); free_sid(sid); return; }
        size_t at = orphan0(), oldest = orphan0();
        for (size_t i = orphan0(); i < thing0(); ++i) {
            if (!owned[i].active) { at = i; oldest = owned.size(); break; }
            if (owned[i].born_us < owned[oldest].born_us) oldest = i;
        }
        if (oldest < owned.size()) { remove_at(oldest, now); at = oldest; } // all in use: the one that has stood longest goes
        Owned& e = owned[at];
        e = Owned{};
        e.active = true; e.sid = sid; e.born_us = e.seen_us = now; e.world = in_world;
        e.until_us = now + static_cast<uint64_t>(cfg.orphan_car_s) * 1'000'000;
        e.b.has_state = true; e.b.pos = from.pos; e.b.heading = from.heading; e.b.sample_us = now;
        e.b.flags = kFlagVehicle; e.b.gen = sid_gen[sid] & 7;
        e.b.detail = from.detail; e.b.detail.ped = e.b.detail.ped2 = e.b.detail.yaw = 0; e.b.detail.pitch = 0; e.b.detail.weapon = 0;
        e.b.detail.on &= static_cast<uint8_t>(~(kCarEngine | kCarHorn | kCarSiren));
        e.b.meta.kind = Kind::Vehicle; e.b.meta.model = model; e.b.meta.k = kParkedK; e.b.meta.look = from.meta.look;
        e.of = of;
        e.b.meta_ver = ++meta_clock;
        by_sid[sid] = static_cast<int32_t>(at);
        entity_count++;
    }
    // Back in the same game after a lost connection: the car it lists (or drives) is the one that was kept for it.
    uint16_t back_to(const Client& c, uint64_t model, Vec3 pos, uint64_t now) {
        for (size_t i = orphan0(); i < thing0(); ++i) {
            Owned& e = owned[i];
            if (!e.active || e.of != c.name || e.b.meta.model != model || e.world != c.world) continue;
            if (!near(e.b.pos, pos, 10.0f) && now - c.joined_us > 10'000'000) continue;
            const uint16_t sid = e.sid;
            remove_at(i, now, true);
            return sid;
        }
        return kNoLink;
    }
    // street_only: what the street's authority alone may list; its mission's things and its parked car stay.
    void remove_all_owned(int slot, uint64_t now, bool street_only = false) {
        if (clients[static_cast<size_t>(slot)].owned_n <= 0) return;
        for (int k = 0; k < (street_only ? kMissionK0 : kMaxOwned); ++k) remove_owned(slot, k, now);
    }

    // ---- the log, the saved world -------------------------------------------------
    void say_log(const std::string& line) { if (cfg.log) cfg.log(line); }
    void logf(const char* fmt, ...) __attribute__((format(printf, 2, 3))) {
        if (!cfg.log) return;
        char b[1024];
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(b, sizeof b, fmt, ap);
        va_end(ap);
        cfg.log(b);
    }
    bool played_long(const Client& c, uint64_t now) const {
        return now - std::min(now, c.joined_us) >= static_cast<uint64_t>(std::max(cfg.remember_after_s, 0)) * 1'000'000;
    }
    // The saved record of this player in `world`, made if it has played long enough (the one
    // seen longest ago gives way when the table is full). A record belongs to the key it was made
    // with (none: to nobody): a key that comes later to a name made without one does not take it.
    // The autosave, a player leaving and the next start all go by what this says.
    SavedPlayer* record(const Client& c, uint64_t now) {
        if (!c.b.has_state) return nullptr;
        auto it = world.players.find(c.name);
        if (it != world.players.end()) return &it->second;
        if (!played_long(c, now)) return nullptr;
        if (world.players.size() >= World::kMaxPlayers) {
            std::set<std::string_view> here; // (a player who is here is not the one to forget, however long ago it came)
            for (const Client& o : clients) if (o.active) here.insert(o.name);
            auto oldest = world.players.end();
            for (auto i = world.players.begin(); i != world.players.end(); ++i)
                if ((oldest == world.players.end() || i->second.last_seen < oldest->second.last_seen) && !here.count(i->first)) oldest = i;
            if (oldest == world.players.end()) return nullptr;
            dirty_players.insert(oldest->first);
            world.players.erase(oldest);
        }
        SavedPlayer& p = world.players[c.name];
        fill(p, c, now);
        p.seconds = 0; // (added when it leaves)
        p.owner = c.ident;
        return &p;
    }
    void fill(SavedPlayer& p, const Client& c, uint64_t now) const {
        p.pos = c.b.pos; p.heading = c.b.heading; p.world = c.place_world;
        p.has_home = !p.world || c.has_home;
        p.home = p.world ? c.home : p.pos; p.home_heading = p.world ? c.home_heading : p.heading;
        p.health = c.dead ? 0 : c.health;
        p.seconds += static_cast<double>(now - std::min(now, c.joined_us)) * 1e-6;
        p.last_seen = wall_us() / 1'000'000;
    }
    void remember(const Client& c, uint64_t now) {
        if (SavedPlayer* p = record(c, now)) { fill(*p, c, now); world_dirty = true; dirty_players.insert(c.name); }
    }
    // The world is written by a thread of its own: a slow disk never holds up a tick. `wait`:
    // the caller wants it on the disk before it goes on (an admin's save, the server stopping).
    // The saver keeps its own copy of the world (`disk`, seeded once at start). A save hands it
    // only what changed since the last one, by key: the tick pays for the changes, never for the
    // whole world (ten thousand players and a script's store would be a copy of megabytes).
    struct Delta {
        std::map<std::string, std::optional<SavedPlayer>> players; // nullopt: gone
        std::map<std::string, std::optional<std::string>> vars, store;
        void merge(Delta&& o) {
            for (auto& [k, v] : o.players) players.insert_or_assign(k, std::move(v));
            for (auto& [k, v] : o.vars) vars.insert_or_assign(k, std::move(v));
            for (auto& [k, v] : o.store) store.insert_or_assign(k, std::move(v));
        }
        void apply(World& w) && {
            for (auto& [k, v] : players) { if (v) w.players.insert_or_assign(k, std::move(*v)); else w.players.erase(k); }
            for (auto& [k, v] : vars) { if (v) w.vars.insert_or_assign(k, std::move(*v)); else w.vars.erase(k); }
            for (auto& [k, v] : store) { if (v) w.store.insert_or_assign(k, std::move(*v)); else w.store.erase(k); }
        }
    };
    struct SaveJob { std::optional<Delta> d; std::optional<std::set<std::string>> bans; };
    std::set<std::string> dirty_players, dirty_vars, dirty_store; // changed since the last save was handed over
    World disk; // the saver's: touched by the tick thread only before the saver starts
    std::thread saver;
    std::mutex save_mu;
    std::condition_variable save_cv, save_done_cv;
    std::optional<SaveJob> save_job;
    bool save_busy = false, save_quit = false, save_ok = true;
    int save_failed = 0;
    bool bans_bad = false;
    void saver_run() {
        std::unique_lock<std::mutex> lock(save_mu);
        for (;;) {
            save_cv.wait(lock, [&] { return save_job || save_quit; });
            if (!save_job) break; // told to stop, and nothing left to write
            SaveJob job = std::move(*save_job);
            save_job.reset(); save_busy = true;
            lock.unlock();
            bool ok = true, bans_ok = true;
            if (job.d) { std::move(*job.d).apply(disk); ok = disk.save(cfg.world_file); }
            if (job.bans) bans_ok = write_bans(cfg.ban_file, *job.bans);
            lock.lock();
            save_busy = false;
            if (job.d) { save_ok = ok; if (!ok) ++save_failed; else save_failed = 0; } // a later write that worked: the world on disk is whole again
            if (!bans_ok) bans_bad = true;
            save_done_cv.notify_all();
        }
    }
    ~Impl() {
        if (saver.joinable()) {
            { std::lock_guard<std::mutex> lock(save_mu); save_quit = true; }
            save_cv.notify_all();
            saver.join();
        }
    }
    // Hands the saver a job, or adds to the one it has not started on.
    void hand_over(std::unique_lock<std::mutex>&, std::optional<Delta> d, std::optional<std::set<std::string>> list) {
        if (!save_job) save_job.emplace();
        if (d) { if (save_job->d) save_job->d->merge(std::move(*d)); else save_job->d = std::move(d); }
        if (list) save_job->bans = std::move(list);
        if (!saver.joinable()) saver = std::thread([this] { saver_run(); });
        save_cv.notify_all();
    }
    void wait_saver() {
        std::unique_lock<std::mutex> lock(save_mu);
        save_done_cv.wait(lock, [&] { return !save_job && !save_busy; });
    }
    Delta take_delta(uint64_t now) {
        for (const Client& c : clients) if (c.active) record(c, now); // whoever has been here long enough has a place in the table, and whoever gives way for it goes from the file too
        Delta d;
        for (const std::string& k : dirty_players) {
            auto it = world.players.find(k);
            d.players.emplace(k, it == world.players.end() ? std::nullopt : std::optional<SavedPlayer>(it->second));
        }
        for (const std::string& k : dirty_vars) {
            auto it = world.vars.find(k);
            d.vars.emplace(k, it == world.vars.end() ? std::nullopt : std::optional<std::string>(it->second));
        }
        for (const std::string& k : dirty_store) {
            auto it = world.store.find(k);
            d.store.emplace(k, it == world.store.end() ? std::nullopt : std::optional<std::string>(it->second));
        }
        dirty_players.clear(); dirty_vars.clear(); dirty_store.clear();
        // Players still here are saved where they are now, their time counted once: in the
        // file only, `world` keeps their record as it was when they came.
        for (const Client& c : clients) {
            if (!c.active || !c.b.has_state) continue;
            const auto it = world.players.find(c.name);
            if (it == world.players.end()) continue;
            SavedPlayer p = it->second;
            fill(p, c, now);
            d.players.insert_or_assign(c.name, std::move(p));
        }
        return d;
    }
    bool save_world(uint64_t now, bool wait = false) {
        last_save_us = now;
        if (cfg.world_file.empty()) return false;
        const uint64_t t0 = now_us();
        { // a write that failed since: said once, and the world is still to be saved
            std::lock_guard<std::mutex> lock(save_mu);
            if (save_failed) { logf("could not write the world to %s", cfg.world_file.c_str()); stats.saves -= std::min<uint64_t>(stats.saves, static_cast<uint64_t>(save_failed)); save_failed = 0; world_dirty = true; }
        }
        Delta d = take_delta(now);
        std::unique_lock<std::mutex> lock(save_mu);
        hand_over(lock, std::move(d), std::nullopt);
        world_dirty = false;
        stats.saves++;
        stats.save_tick_us = now_us() - t0;
        if (!wait) return true;
        save_done_cv.wait(lock, [&] { return !save_job && !save_busy; });
        if (save_ok) return true;
        logf("could not write the world to %s", cfg.world_file.c_str());
        stats.saves--; save_failed = 0; world_dirty = true;
        return false;
    }

    // ---- text and world variables -------------------------------------------------
    // Text from the admin or a script, made fit to show: printable UTF-8 (valid_text), cut to
    // kMaxText where a character ends. What is not valid UTF-8 shows as '?'.
    static std::string clean_text(std::string t) {
        if (t.size() > kMaxText) {
            size_t cut = kMaxText;
            while (cut > 0 && (static_cast<unsigned char>(t[cut]) & 0xC0) == 0x80) --cut;
            t.resize(cut);
        }
        for (char& ch : t) if (static_cast<unsigned char>(ch) < 32 || ch == 127) ch = ' ';
        if (!valid_text(t)) for (char& ch : t) if (static_cast<unsigned char>(ch) >= 0x80) ch = '?';
        return t;
    }
    bool say(int slot, const std::string& text) {
        std::string t = clean_text(text);
        if (slot >= 0) {
            if (slot >= cfg.max_players || !clients[static_cast<size_t>(slot)].active) return false;
            queue_rel(clients[static_cast<size_t>(slot)], RelKind::Text, 0, "", 0, 0, t);
            return true;
        }
        for (Client& c : clients) if (c.active) queue_rel(c, RelKind::Text, 0, "", 0, 0, t);
        return true;
    }
    // `from`: the player whose game said it (-1: a script or the admin, heard everywhere).
    bool set_var(const std::string& key, const std::string& value, int from = -1) {
        const bool from_client = from >= 0;
        if (!valid_name(key) || !valid_value(value)) return false;
        if (signal_key(key)) { // told to who is here now, kept a moment, never saved
            // (The clients' games may hold 8 names at a time, the scripts and the admin 16.)
            const auto theirs = std::count_if(signals.begin(), signals.end(), [](const auto& s) { return s.second.from >= 0; });
            if (!signals.count(key) && (from_client ? theirs >= 8 : static_cast<int>(signals.size()) - theirs >= 16)) return false;
            signals[key] = {value, now_us() + 10'000'000, from};
            // What a game signals is of the world it is in: a jump there moves nobody elsewhere.
            // Each is told whose it is (player: that one's generation, other: its slot + 1) and of
            // which of its own stays in that world (value: its epoch): one that arrives after
            // either has changed is not heard.
            for (Client& c : clients) {
                if (!c.active) continue;
                if (!from_client) { queue_rel(c, RelKind::Var, 0, key, 0, 0, value); continue; }
                const Client& s = clients[static_cast<size_t>(from)];
                if (c.world == s.world && !c.transit) queue_rel(c, RelKind::Var, s.b.gen, key, static_cast<uint16_t>(from + 1), c.epoch, value);
            }
            return true;
        }
        auto it = world.vars.find(key);
        if (it != world.vars.end() && it->second == value) return true;
        if (it == world.vars.end() && world.vars.size() >= 64) return false;
        world.vars[key] = value;
        world_dirty = true; dirty_vars.insert(key);
        for (Client& c : clients) if (c.active) queue_rel(c, RelKind::Var, 0, key, 0, 0, value);
        return true;
    }

    // ---- worlds -------------------------------------------------------------------
    // A player is in one world at a time and sees only what is in it. Moved to another, its
    // street and its mission's things go (its game lists them anew there), the car it left
    // stays in the world it stands in, and those it leaves behind are told it has gone.
    bool set_world(int slot, int to, uint64_t now) {
        if (slot < 0 || slot >= cfg.max_players || to < 0 || to > 255 || !clients[static_cast<size_t>(slot)].active) return false;
        Client& c = clients[static_cast<size_t>(slot)];
        const auto next = static_cast<uint8_t>(to);
        if (c.world == next) return true;
        const size_t parked = static_cast<size_t>(slot) * kMaxOwned + kParkedK;
        if (Owned& left = owned[parked]; left.active) {
            const uint16_t sid = left.sid;
            const Body was = left.b;
            c.parked_taken = true; c.parked_taken_gen = left.cgen; // its game still lists it: not heard, or it would stand in both worlds
            remove_at(parked, now, true);
            orphan(sid, was, was.meta.model, now, c.world);
        }
        let_left_car_stand(c, now);
        remove_all_owned(slot, now);
        if (!c.transit) {
            if (c.b.has_state) world_tombs.push_back({static_cast<uint16_t>(slot), c.b.gen, c.world, now + 500'000});
            if (c.world == 0 && c.b.has_state) { c.has_home = true; c.home = c.b.pos; c.home_heading = c.b.heading; }
        }
        const uint8_t before = c.world;
        c.world = next;
        ++c.epoch; c.transit = true; // from here on only what it says of the new world is heard (arrive)
        c.authority = c.covered = false;
        c.b.vel = {}; c.hist_n = 0;
        for (auto& f : c.flew) f = {};
        eviews[static_cast<size_t>(slot)].clear();
        for (int i = 0; i < cfg.max_players; ++i) { // what it saw is not there any more: all of it is said anew
            View& vw = views[static_cast<size_t>(slot) * cfg.max_players + i];
            View fresh;
            fresh.wait_intro = vw.wait_intro; fresh.intro = vw.intro;
            vw = fresh;
        }
        logf("%s (player %d) goes to world %d", c.name.c_str(), slot, to);
        mission_follows(slot, before, next, now);
        return true;
    }
    // The car it has just got out of, which its game has not listed yet: it stays where it stood.
    void let_left_car_stand(Client& c, uint64_t now) {
        if (c.left_sid == kNoLink) return;
        orphan(c.left_sid, c.left_body, c.left_model, now, c.left_world, c.name);
        c.left_sid = kNoLink;
        // Its game will list it yet: not heard, or it would stand twice.
        c.parked_taken = true; c.parked_taken_gen = kAnyGen; c.parked_taken_model = c.left_model; c.parked_taken_until_us = now + 3'000'000;
    }
    // Is this token this session's, whatever its epoch; and is it of the world the player is in now?
    static bool mine(const Client& c, uint32_t token) { return ((token ^ c.token) & 0xFFFFFFu) == 0; }
    bool current(const Client& c, uint32_t token) {
        if (!c.transit && token == wire_token(c.token, c.epoch)) return true;
        stats.stale_epoch++;
        return false;
    }

    // ---- the host -----------------------------------------------------------------
    // The session's host: its game's time and weather are everyone's. It stays the host until it
    // leaves, or its game has not run for host_grace_s; then the one who has been here longest
    // takes over. (A client without a game has no clock to give: it is host only among its kind.)
    bool can_host(const Client& c) const { return c.active && c.b.has_state && !c.away && !c.transit; }
    void elect_host(uint64_t now) {
        if (host >= 0 && (!clients[static_cast<size_t>(host)].active || clients[static_cast<size_t>(host)].token != host_token)) host = -1;
        auto gameless = [&](int i) { return clients[static_cast<size_t>(i)].ready.kind == ClientKind::Headless; };
        bool runs = false;
        if (host >= 0) {
            runs = can_host(clients[static_cast<size_t>(host)]);
            if (runs) { host_ok_us = now; if (!gameless(host)) return; }
            else if (now - std::min(now, host_ok_us) < static_cast<uint64_t>(std::max(cfg.host_grace_s, 0)) * 1'000'000) return;
        }
        int best = -1;
        for (int i = 0; i < cfg.max_players; ++i) {
            if (!can_host(clients[static_cast<size_t>(i)])) continue;
            if (best < 0 || gameless(i) < gameless(best) || (gameless(i) == gameless(best) && clients[static_cast<size_t>(i)].joined_us < clients[static_cast<size_t>(best)].joined_us)) best = i;
        }
        if (best < 0 || best == host || (runs && gameless(best))) return;
        host = best; host_token = clients[static_cast<size_t>(best)].token; host_ok_us = now;
        logf("%s (player %d) is the host now", clients[static_cast<size_t>(best)].name.c_str(), best);
    }

    // ---- what a script puts in the world ------------------------------------------
    // A vehicle or a ped that stands where the script said, for everyone in that world. A
    // vehicle can be driven off like any car that stands; from then on it is its driver's.
    int thing_create(Kind kind, uint64_t model, Vec3 pos, float heading, int in_world, uint64_t now) {
        if (!model || !world_pos(pos) || !std::isfinite(heading) || in_world < 0 || in_world > 255 || (kind != Kind::Ped && kind != Kind::Vehicle)) return -1;
        size_t at = owned.size();
        for (size_t i = thing0(); i < owned.size(); ++i) if (!owned[i].active) { at = i; break; }
        if (at == owned.size()) return -1;
        const uint16_t sid = alloc_sid();
        if (sid == kNoLink) return -1;
        Owned& e = owned[at];
        e = Owned{};
        e.active = true; e.sid = sid; e.born_us = e.seen_us = now; e.world = static_cast<uint8_t>(in_world);
        e.b.has_state = true; e.b.pos = pos; e.b.heading = wrap_angle(heading); e.b.sample_us = now;
        e.b.flags = kind == Kind::Vehicle ? kFlagVehicle : 0; e.b.gen = sid_gen[sid] & 7;
        e.b.meta.kind = kind; e.b.meta.model = model; e.b.meta.k = kind == Kind::Vehicle ? kParkedK : 0;
        e.b.meta_ver = ++meta_clock;
        by_sid[sid] = static_cast<int32_t>(at);
        entity_count++;
        stats.peak_entities = std::max(stats.peak_entities, entity_count);
        return sid;
    }
    bool thing_remove(int id, uint64_t now) {
        if (id < kEntityBase || id >= kNoLink || by_sid[static_cast<size_t>(id)] < static_cast<int32_t>(thing0())) return false;
        remove_at(static_cast<size_t>(by_sid[static_cast<size_t>(id)]), now);
        return true;
    }
    void tell_mark(Client& c, int id) {
        const Mark& m = marks[id];
        char at[64] = "";
        if (m.kind != MarkKind::None) std::snprintf(at, sizeof at, "%.2f %.2f %.2f %.1f", static_cast<double>(m.pos.x), static_cast<double>(m.pos.y), static_cast<double>(m.pos.z), static_cast<double>(m.radius));
        queue_rel(c, RelKind::Mark, static_cast<uint16_t>(id), m.label, m.world, static_cast<uint8_t>(m.kind), at, 0, 0, m.gen);
    }
    bool mark_for(const Mark& m, int slot) const { return m.only < 0 || (m.only == slot && clients[static_cast<size_t>(slot)].token == m.only_token); }
    bool mark_set(int id, MarkKind kind, Vec3 pos, float radius, const std::string& label, int in_world, int only) {
        if (id < 0 || id >= kMaxMarks || !world_pos(pos) || !std::isfinite(radius) || radius < 0 || radius > 1000 || in_world < 0 || in_world > 255 ||
            label.size() > kMaxName || !valid_value(label) || only >= cfg.max_players || (only >= 0 && !clients[static_cast<size_t>(only)].active)) return false;
        mark_clear(id);
        if (kind == MarkKind::None) return true;
        Mark& m = marks[id];
        m.kind = kind; m.world = static_cast<uint8_t>(in_world); m.pos = pos; m.radius = radius; m.label = label;
        if (++mark_gen == 0) ++mark_gen;
        m.gen = mark_gen;
        if (kind == MarkKind::Area) areas++;
        m.only = only; m.only_token = only >= 0 ? clients[static_cast<size_t>(only)].token : 0;
        for (int i = 0; i < cfg.max_players; ++i) if (clients[static_cast<size_t>(i)].active && mark_for(m, i)) tell_mark(clients[static_cast<size_t>(i)], id);
        return true;
    }
    bool mark_clear(int id) {
        if (id < 0 || id >= kMaxMarks) return false;
        Mark& m = marks[id];
        if (m.kind == MarkKind::None) return true;
        const Mark was = m;
        forget_mark(m);
        for (int i = 0; i < cfg.max_players; ++i) if (clients[static_cast<size_t>(i)].active && mark_for(was, i)) tell_mark(clients[static_cast<size_t>(i)], id);
        return true;
    }
    void forget_mark(Mark& m) { if (m.kind == MarkKind::Area) areas--; m = Mark{}; }
    // Who has walked into an Area, said to the scripts once per crossing. Each step a player
    // takes is looked at whole, from where it was to where it is: a fast car that is in on one
    // side and out on the other between two states has still been there. (A jump has only its
    // end.) Out again is a metre past the edge, so standing on it is not one entry after another.
    void watch_step(int slot, Vec3 from, bool jump) {
        const Client& c = clients[static_cast<size_t>(slot)];
        if (!areas || !script || c.dead || c.away || c.transit) return;
        for (int id = 0; id < kMaxMarks; ++id) {
            Mark& m = marks[id];
            if (m.kind != MarkKind::Area || m.world != c.world || !mark_for(m, slot)) continue;
            const auto at = std::find(m.in.begin(), m.in.end(), c.token);
            const float d2 = (c.b.pos - m.pos).length2();
            float s = 0;
            if (at != m.in.end()) { if (d2 > (m.radius + 1.0f) * (m.radius + 1.0f)) m.in.erase(at); continue; }
            const bool inside = d2 <= m.radius * m.radius;
            if (!inside && (jump || !segments_within(from, c.b.pos, m.pos, m.pos, m.radius, s))) continue;
            if (inside) m.in.push_back(c.token);
            stats.reached++;
            later("reach", {slot, id});
        }
    }
    // Once a second: whoever died, left or is on its way elsewhere is in no Area any more.
    void watch_marks() {
        if (!areas) return;
        std::unordered_map<uint32_t, const Client*> here;
        for (const Client& c : clients) if (c.active && c.b.has_state && !c.dead && !c.away && !c.transit) here[c.token] = &c;
        for (Mark& m : marks)
            if (m.kind == MarkKind::Area) std::erase_if(m.in, [&](uint32_t token) { const auto it = here.find(token); return it == here.end() || it->second->world != m.world; });
    }
    // What a client's game can do. Kept for the operator (the `ready` command) and logged when
    // it matters: the first time, when something was lost to a fault, and when it goes off.
    void on_ready(Client& c, int slot, Reader& r, uint64_t now) {
        ReadyMsg m;
        if (!decode(m, r) || !mine(c, m.token)) { stats.bad_packets++; return; }
        if (!within_rate(c, now)) return;
        if (c.ready_seq && static_cast<int32_t>(m.seq - c.ready_seq) <= 0) return;
        c.ready_seq = m.seq;
        const bool first = c.ready.kind == ClientKind::Unknown, worse = (m.r.lost & ~c.ready.lost) || (m.r.off && !c.ready.off);
        c.ready = m.r;
        if (first || (worse && now - c.ready_log_us > 1'000'000)) { c.ready_log_us = now; log_ready(slot, false); }
    }
    void log_ready(int slot, bool all) {
        const Client& c = clients[static_cast<size_t>(slot)];
        const Ready& q = c.ready;
        if (q.kind == ClientKind::Unknown) { logf("  %d %s: has not said what it can do", slot, c.name.c_str()); return; }
        if (q.kind == ClientKind::Headless) { logf("  %d %s: a client without a game", slot, c.name.c_str()); return; }
        char fault[80] = "no faults";
        if (q.faults) std::snprintf(fault, sizeof fault, "%u native fault%s, the last in 0x%016llX", q.faults, q.faults == 1 ? "" : "s", static_cast<unsigned long long>(q.last_fault));
        if (q.off) { logf("  %d %s: game build %u; the plugin has SWITCHED ITSELF OFF; %s", slot, c.name.c_str(), q.build, fault); return; }
        const uint32_t never = q.on & ~q.can & ~q.lost;
        logf("  %d %s: game build %u; %s; %s", slot, c.name.c_str(), q.build, fault, never ? ("not in this game: " + able_text(never)).c_str() : "all it has switched on is there");
        if (q.lost) logf("      lost to faults: %s", able_text(q.lost).c_str());
        if (!all) return;
        if (kAbleAll & ~q.on) logf("      switched off by the player: %s", able_text(kAbleAll & ~q.on).c_str());
        logf("      seen to work: %s", able_text(q.proven).c_str());
        if (q.on & q.can & ~q.proven) logf("      not confirmed yet: %s", able_text(q.on & q.can & ~q.proven).c_str());
    }
    void answer(Client& c, Answered what, uint32_t seq, uint8_t result) {
        uint8_t b[32];
        send_sealed(c, b, encode(AnswerMsg{what, seq, result}, b, sizeof b));
    }
    // The player pressed the use key in a mark. Every press is answered, and its copies are
    // answered the same.
    void on_use(Client& c, int slot, Reader& r, uint64_t now) {
        UseMsg m;
        if (!decode(m, r) || !mine(c, m.token)) { stats.bad_packets++; return; }
        if (!within_rate(c, now)) return;
        if (const auto* said = c.uses.find(m.seq)) { answer(c, Answered::Use, m.seq, said->result); return; }
        if (c.uses.past(m.seq)) return;
        const UseEnd how = use_mark(c, slot, m, now);
        c.uses.put(m.seq, static_cast<uint8_t>(how));
        answer(c, Answered::Use, m.seq, static_cast<uint8_t>(how));
    }
    UseEnd use_mark(Client& c, int slot, const UseMsg& m, uint64_t now) {
        if (!current(c, m.token) || !c.b.has_state || c.dead || c.away) return UseEnd::NotNow;
        const Mark& k = marks[m.mark];
        const float reach = k.radius + 2.0f;
        if (k.kind != MarkKind::Use || k.gen != m.gen || k.world != c.world || !mark_for(k, slot)) return UseEnd::Gone;
        if ((c.b.pos - k.pos).length2() > reach * reach) return UseEnd::TooFar;
        if (now - c.use_us < 250'000) { stats.rate_limited++; return UseEnd::TooSoon; }
        c.use_us = now;
        stats.uses++;
        return ask("use", {slot, static_cast<int>(m.mark)}) == -1 ? UseEnd::Refused : UseEnd::Done;
    }
    // ---- what scripts are told ----------------------------------------------------
    // What a script only hears of waits for the end of the tick, in order, and is told within the
    // time a tick has for it: a slow handler holds up the scripts, not the players. What it can
    // refuse is asked on the spot (`ask`), and that time comes off the same budget.
    struct Event { const char* name; struct Arg { ScriptArg::T t; long long i; std::string s; }; std::vector<Arg> args; };
    std::deque<Event> events;
    std::deque<std::string> admin; // commands whose turn has not come
    int leaves_queued = 0;
    uint64_t script_us = 0;        // scripts and commands have taken this much of the tick
    int ask(const char* name, std::initializer_list<ScriptArg> args) {
        if (!script) return 0;
        const uint64_t t0 = now_us();
        const int got = script->emit(name, args);
        script_us += now_us() - t0;
        return got;
    }
    void later(const char* name, std::initializer_list<ScriptArg> args = {}) {
        if (!script) return;
        const std::string_view n(name);
        // Far behind (a script that never keeps up): what it can do without is let go first. A
        // `second` that has not been told yet stands for the next one too.
        if (n == "second" && std::any_of(events.begin(), events.end(), [](const Event& e) { return std::string_view(e.name) == "second"; })) return;
        if (events.size() >= (n == "hit" || n == "reach" || n == "mission" ? 1024u : 8192u)) { stats.shed_script++; return; }
        Event e{name, {}};
        for (const ScriptArg& a : args) e.args.push_back({a.t, a.i, std::string(a.s)});
        if (n == "leave") leaves_queued++;
        events.push_back(std::move(e));
    }
    void tell_one() {
        const Event e = std::move(events.front());
        events.pop_front();
        if (std::string_view(e.name) == "leave") leaves_queued--;
        std::vector<ScriptArg> args(e.args.size());
        for (size_t i = 0; i < args.size(); ++i) { args[i].t = e.args[i].t; args[i].i = e.args[i].i; args[i].s = e.args[i].s; }
        const uint64_t t0 = now_us();
        script->emit(e.name, args.data(), args.size());
        script_us += now_us() - t0;
    }
    // At the end of a tick: events and the admin's commands, at least one of each, then as many
    // as the budget holds.
    void run_aside(uint64_t now) {
        { std::lock_guard<std::mutex> lock(cmd_mu); for (std::string& line : cmds) admin.push_back(std::move(line)); cmds.clear(); }
        const uint64_t budget = static_cast<uint64_t>(std::max(cfg.script_budget_ms, 1)) * 1000;
        for (bool first = true; !events.empty() && (first || script_us < budget); first = false) tell_one();
        for (bool first = true; !admin.empty() && (first || script_us < budget); first = false) {
            const std::string line = std::move(admin.front());
            admin.pop_front();
            const uint64_t t0 = now_us();
            run_command(line, now);
            script_us += now_us() - t0;
        }
        if (!events.empty() || !admin.empty()) stats.script_behind++;
        stats.script_us += script_us;
        stats.script_max_us = std::max(stats.script_max_us, script_us);
        script_us = 0;
    }
    // Not hit: a player whose game is not running cannot get out of the way. Not for long,
    // and not for one who was being shot at when it stopped.
    bool shielded(const Client& c, uint64_t now) const {
        return cfg.away_safe && c.away && c.shield_us && now - c.shield_us < static_cast<uint64_t>(std::max(cfg.away_hold_s, 0)) * 1'000'000 &&
               (!c.last_hit_us || c.shield_us - std::min(c.shield_us, c.last_hit_us) > 5'000'000);
    }

    // ---- health -------------------------------------------------------------------
    void set_dead(int slot, int killer, uint64_t now) {
        Client& c = clients[static_cast<size_t>(slot)];
        if (!c.active || c.dead) return;
        c.dead = true; c.health = 0; c.died = c.client_dead; c.knows_us = 0;
        c.dead_until_us = now + static_cast<uint64_t>(std::max(cfg.respawn_ms, 0)) * 1000;
        c.b.flags |= kFlagDead;
        if (c.b.flags & kFlagVehicle) c.b.detail = car_only(c.b.detail); else { c.b.detail = {}; if (c.b.meta.look.known) { c.b.meta.look = {}; c.b.meta_ver++; } }
        stats.deaths++;
        later("death", {slot, killer >= 0 ? ScriptArg(killer) : ScriptArg()});
    }
    void revive(int slot, uint64_t now) {
        Client& c = clients[static_cast<size_t>(slot)];
        c.dead = false; c.health = 100; c.last_hit_us = 0; ++c.life; c.hurt = 0;
        c.life_since_us = now; c.hist_n = 0;
        c.b.flags = static_cast<uint8_t>(c.b.flags & ~kFlagDead);
        c.b.detail_us = c.b.look_us = 0;
        later("respawn", {slot});
    }
    bool set_health(int slot, int hp, uint64_t now) {
        if (slot < 0 || slot >= cfg.max_players || !clients[static_cast<size_t>(slot)].active) return false;
        Client& c = clients[static_cast<size_t>(slot)];
        hp = std::clamp(hp, 0, 100);
        if (hp == 0) { set_dead(slot, -1, now); return true; }
        if (c.dead) return false; // the dead come back on their own
        c.health = hp;
        return true;
    }

    // ---- kick and ban -------------------------------------------------------------
    bool refused(const Addr& from, uint64_t now) {
        if (bans.empty() && kicked_until.empty()) return false;
        const std::string ip = ip_text(from), group = group_text(from);
        if (bans.count(ip) || bans.count(group)) return true;
        auto k = kicked_until.find(group);
        if (k == kicked_until.end()) return false;
        if (now < k->second) return true;
        kicked_until.erase(k);
        return false;
    }
    void load_bans() {
        if (cfg.ban_file.empty()) return;
        FILE* f = std::fopen(cfg.ban_file.c_str(), "r");
        if (!f) return;
        char line[128];
        while (std::fgets(line, sizeof line, f)) {
            std::string t = line;
            while (!t.empty() && (t.back() == '\n' || t.back() == '\r' || t.back() == ' ')) t.pop_back();
            Addr a;
            bool whole = false;
            if (!t.empty() && t[0] != '#' && parse_literal(t, a, &whole)) bans.insert(whole ? group_text(a) : ip_text(a));
        }
        std::fclose(f);
    }
    void save_bans() { // the saver writes it: a slow disk is no reason to hold up a tick
        if (cfg.ban_file.empty()) return;
        std::unique_lock<std::mutex> lock(save_mu);
        hand_over(lock, std::nullopt, bans);
    }
    static bool write_bans(const std::string& path, const std::set<std::string>& list) {
        const std::string tmp = path + ".tmp";
        FILE* f = std::fopen(tmp.c_str(), "w");
        if (!f) return false;
        std::fputs("# mp-server: banned addresses, one per line\n", f);
        for (const std::string& b : list) std::fprintf(f, "%s\n", b.c_str());
        bool ok = std::fflush(f) == 0 && !std::ferror(f) && ::fsync(fileno(f)) == 0;
        ok = std::fclose(f) == 0 && ok;
        if (!ok || std::rename(tmp.c_str(), path.c_str()) != 0) { std::remove(tmp.c_str()); return false; }
        World::sync_dir(path);
        return true;
    }
    // An address literal only: a ban never waits on a name lookup. An IPv6 address may end in
    // /64 (`whole`: the group, group_text).
    static bool parse_literal(std::string text, Addr& out, bool* whole = nullptr) {
        in_addr a4; in6_addr a6;
        if (whole) *whole = false;
        if (inet_pton(AF_INET, text.c_str(), &a4) == 1) { out = Addr{}; out.ip[10] = out.ip[11] = 0xFF; std::memcpy(out.ip + 12, &a4, 4); return true; }
        const bool slash = text.size() > 3 && text.compare(text.size() - 3, 3, "/64") == 0;
        if (slash) text.resize(text.size() - 3);
        if (inet_pton(AF_INET6, text.c_str(), &a6) == 1) { out = Addr{}; std::memcpy(out.ip, &a6, 16); if (whole) *whole = slash && !out.v4(); return !slash || !out.v4(); }
        return false;
    }
    void kick(int slot, bool ban, uint64_t now) {
        Client& c = clients[static_cast<size_t>(slot)];
        if (!c.active) return;
        std::string ip = group_text(c.addr), name = c.name; // an IPv6 player can take any address of its /64: all of them
        send_sealed(c, buf, encode_bye(c.token, ban ? Bye::Banned : Bye::Kicked, buf, sizeof buf));
        if (ban) { bans.insert(ip); save_bans(); } else kicked_until[ip] = now + 60'000'000;
        stats.kicks++;
        drop(slot, false);
        logf("%s %s (%s)%s", ban ? "banned" : "kicked", name.c_str(), ip.c_str(), ban ? "" : ": not let back in for a minute");
    }
    // A slot number or a name.
    int find_player(const std::string& who) const {
        if (!who.empty() && std::all_of(who.begin(), who.end(), [](char ch) { return ch >= '0' && ch <= '9'; })) {
            if (who.size() > 6) return -1;
            int slot = std::atoi(who.c_str());
            return slot >= 0 && slot < cfg.max_players && clients[static_cast<size_t>(slot)].active ? slot : -1;
        }
        for (int i = 0; i < cfg.max_players; ++i) if (clients[static_cast<size_t>(i)].active && clients[static_cast<size_t>(i)].name == who) return i;
        return -1;
    }
    PlayerInfo info(int slot, uint64_t now) const {
        const Client& c = clients[static_cast<size_t>(slot)];
        PlayerInfo p;
        p.id = slot; p.name = c.name; p.ip = ip_text(c.addr); p.pos = c.b.pos; p.heading = c.b.heading;
        p.health = c.dead ? 0 : c.health; p.dead = c.dead; p.in_vehicle = (c.b.flags & kFlagVehicle) != 0; p.host = slot == host;
        p.seconds = static_cast<double>(now - std::min(now, c.joined_us)) * 1e-6;
        p.ping_ms = static_cast<float>(c.delay_us) * 2e-3f;
        p.world = c.world; p.away = c.away || c.transit;
        return p;
    }
    void run_command(const std::string& line, uint64_t now) {
        size_t a = line.find_first_not_of(" \t");
        if (a == std::string::npos) return;
        size_t e = line.find_first_of(" \t", a);
        std::string name = line.substr(a, e == std::string::npos ? std::string::npos : e - a), rest;
        if (e != std::string::npos) { size_t r0 = line.find_first_not_of(" \t", e); if (r0 != std::string::npos) rest = line.substr(r0); }
        while (!rest.empty() && (rest.back() == ' ' || rest.back() == '\r' || rest.back() == '\n')) rest.pop_back();
        std::string first = rest.substr(0, rest.find(' ')), tail = rest.find(' ') == std::string::npos ? std::string{} : rest.substr(rest.find(' ') + 1);
        if (name == "help") {
            say_log("commands: players | ready [WHO] | kick WHO | ban WHO-or-ADDRESS | unban ADDRESS | bans | say TEXT | tell WHO TEXT | health WHO 0-100 | world WHO 0-255 | vars | set KEY VALUE | mission [pass|fail|clear [WORLD]] | marks | things | scripts | save | help   (WHO: a name or a player number)");
        } else if (name == "players" || name == "list") {
            logf("%d of %d players", player_count, cfg.max_players);
            for (int i = 0; i < cfg.max_players; ++i) {
                if (!clients[static_cast<size_t>(i)].active) continue;
                PlayerInfo p = info(i, now);
                char w[24] = "";
                if (p.world) std::snprintf(w, sizeof w, "  world %d", p.world);
                char missed[64] = "";
                if (const uint64_t n = clients[static_cast<size_t>(i)].chat_missed) std::snprintf(missed, sizeof missed, "  (%llu chat lines not sent to it)", static_cast<unsigned long long>(n));
                logf("  %d %s  %s  health %d%s  at %.0f %.0f %.0f%s%s%s  ping %.0f ms  %.0f min%s%s", p.id, p.name.c_str(), p.ip.c_str(), p.health, p.dead ? " (dead)" : "", static_cast<double>(p.pos.x),
                     static_cast<double>(p.pos.y), static_cast<double>(p.pos.z), p.in_vehicle ? " (in a vehicle)" : "", w, p.away ? "  (loading)" : "", static_cast<double>(p.ping_ms), p.seconds / 60.0, p.host ? "  host" : "", missed);
            }
        } else if (name == "ready") {
            const int slot = first.empty() ? -1 : find_player(first);
            if (!first.empty() && slot < 0) logf("no player '%s'", first.c_str());
            for (int i = 0; i < cfg.max_players; ++i)
                if (clients[static_cast<size_t>(i)].active && (first.empty() || i == slot)) log_ready(i, true);
        } else if (name == "kick" || name == "ban") {
            int slot = find_player(first);
            Addr lit;
            bool whole = false;
            if (slot >= 0) kick(slot, name == "ban", now);
            else if (name == "ban" && parse_literal(first, lit, &whole)) {
                std::string ip = whole ? group_text(lit) : ip_text(lit);
                bans.insert(ip); save_bans();
                for (int i = 0; i < cfg.max_players; ++i)
                    if (const Client& o = clients[static_cast<size_t>(i)]; o.active && (ip_text(o.addr) == ip || group_text(o.addr) == ip)) kick(i, true, now);
                logf("banned %s", ip.c_str());
            } else logf("no player '%s'", first.c_str());
        } else if (name == "unban") {
            Addr lit;
            bool whole = false;
            const bool parsed = parse_literal(first, lit, &whole);
            std::string ip = parsed ? (whole ? group_text(lit) : ip_text(lit)) : first;
            bool was = bans.erase(ip) > 0;
            if (parsed && !whole && !lit.v4()) was |= bans.erase(group_text(lit)) > 0; // a player's ban covers its /64
            kicked_until.erase(parsed ? group_text(lit) : ip);
            if (was) save_bans();
            logf(was ? "unbanned %s" : "%s was not banned", ip.c_str());
        } else if (name == "bans") {
            logf("%zu banned", bans.size());
            for (const std::string& b : bans) logf("  %s", b.c_str());
        } else if (name == "say") {
            say(-1, rest);
            logf("said: %s", clean_text(rest).c_str());
        } else if (name == "tell") {
            int slot = find_player(first);
            if (slot >= 0) say(slot, tail); else logf("no player '%s'", first.c_str());
        } else if (name == "health") {
            int slot = find_player(first);
            if (slot < 0 || tail.empty() || !set_health(slot, std::atoi(tail.c_str()), now)) logf("health WHO 0-100 (and not for the dead)");
        } else if (name == "world") {
            int slot = find_player(first);
            if (slot < 0 || tail.empty() || tail.size() > 3 || !std::all_of(tail.begin(), tail.end(), [](char ch) { return ch >= '0' && ch <= '9'; }) || !set_world(slot, std::atoi(tail.c_str()), now)) logf("world WHO 0-255");
        } else if (name == "marks") {
            int n = 0;
            for (int i = 0; i < kMaxMarks; ++i) {
                const Mark& m = marks[i];
                if (m.kind == MarkKind::None) continue;
                ++n;
                logf("  mark %d '%s': %s at %.0f %.0f %.0f, radius %.0f, world %d%s", i, m.label.c_str(), m.kind == MarkKind::Point ? "a point" : m.kind == MarkKind::Area ? "an area" : "to use",
                     static_cast<double>(m.pos.x), static_cast<double>(m.pos.y), static_cast<double>(m.pos.z), static_cast<double>(m.radius), m.world, m.only >= 0 ? ", for one player" : "");
            }
            logf("%d marks", n);
        } else if (name == "things") {
            int n = 0;
            for (size_t i = orphan0(); i < owned.size(); ++i) {
                const Owned& th = owned[i];
                if (!th.active) continue;
                ++n;
                logf("  %u: a %s %s at %.0f %.0f %.0f, world %d", th.sid, th.b.meta.kind == Kind::Vehicle ? "vehicle" : "ped", i < thing0() ? "a player left" : "a script put there",
                     static_cast<double>(th.b.pos.x), static_cast<double>(th.b.pos.y), static_cast<double>(th.b.pos.z), th.world);
            }
            logf("%d things nobody owns", n);
        } else if (name == "scripts") {
            if (!script) { say_log("no script is running"); return; }
            logf("scripts: %zu events waiting, %llu let go, %llu ticks ended behind; the most in one tick %.1f ms", events.size(), static_cast<unsigned long long>(stats.shed_script),
                 static_cast<unsigned long long>(stats.script_behind), static_cast<double>(stats.script_max_us) / 1000.0);
            for (const auto& [event, cost] : script->costs())
                logf("  %s: %llu times, %.3f ms on average, %.1f ms at most, %.1f ms in all", event.c_str(), static_cast<unsigned long long>(cost.calls),
                     static_cast<double>(cost.total_us) / 1000.0 / static_cast<double>(std::max<uint64_t>(cost.calls, 1)), static_cast<double>(cost.max_us) / 1000.0, static_cast<double>(cost.total_us) / 1000.0);
        } else if (name == "vars") {
            logf("%zu world variables", world.vars.size());
            for (const auto& [k, v] : world.vars) logf("  %s = %s", k.c_str(), v.c_str());
        } else if (name == "set") {
            if (first.empty() || !set_var(first, tail)) logf("set KEY VALUE (the key: letters, digits, _ . -; at most 64 variables)");
        } else if (name == "mission") {
            if (first == "pass" || first == "fail" || first == "clear") {
                for (int w = 0; w <= kEverywhere; ++w) {
                    Mission& mission = missions[static_cast<size_t>(w)];
                    if (mission.state == MissionSt::None || (!tail.empty() && std::atoi(tail.c_str()) != w)) continue;
                    if (mission.state == MissionSt::Running) mission_set(w, mission.owner, first == "pass" ? MissionSt::Passed : first == "fail" ? MissionSt::Failed : MissionSt::Over, mission.stage, false, mission.name, mission.goal, now, true);
                    if (first == "clear") mission_set(w, mission.owner, MissionSt::None, 0, false, "", "", now, true);
                }
            }
            bool any = false;
            for (int w = 0; w <= kEverywhere; ++w) {
                const Mission& mission = missions[static_cast<size_t>(w)];
                if (mission.state == MissionSt::None) continue;
                any = true;
                logf("mission '%s' of %s %s: %s, part %d%s%s%s", mission.name.c_str(), mission.owner < 0 ? "a script" : clients[static_cast<size_t>(mission.owner)].name.c_str(), mission_where(w).c_str(), mission_word(mission.state),
                     mission.stage, mission.cut ? ", in a cutscene" : "", mission.goal.empty() ? "" : ": ", mission.goal.c_str());
            }
            if (!any) say_log("no mission");
        } else if (name == "save") {
            if (cfg.world_file.empty()) say_log("no world file: start the server with --world FILE");
            else if (save_world(now, true)) logf("saved to %s", cfg.world_file.c_str());
        } else if (ask("command", {name, rest}) != 1) {
            logf("unknown command '%s': try help", name.c_str());
        }
    }

    // ---- what a script may do (ScriptApi) -----------------------------------------
    void script_log(const std::string& line) override { say_log(line); }
    std::vector<PlayerInfo> script_players() override {
        std::vector<PlayerInfo> all;
        uint64_t now = now_us();
        for (int i = 0; i < cfg.max_players; ++i) if (clients[static_cast<size_t>(i)].active) all.push_back(info(i, now));
        return all;
    }
    bool script_kick(int id, bool ban) override {
        if (id < 0 || id >= cfg.max_players || !clients[static_cast<size_t>(id)].active) return false;
        kicks.push_back({id, clients[static_cast<size_t>(id)].token, ban});
        return true;
    }
    bool script_set_health(int id, int health) override { return set_health(id, health, now_us()); }
    bool script_say(int id, const std::string& text) override { return say(id, text); }
    bool script_set_var(const std::string& key, const std::string& value) override { return set_var(key, value); }
    bool script_get_var(const std::string& key, std::string& value) override {
        if (auto s = signals.find(key); s != signals.end()) { value = s->second.value; return true; }
        auto it = world.vars.find(key);
        if (it == world.vars.end()) return false;
        value = it->second;
        return true;
    }
    bool script_save(const std::string& key, const std::string* value) override {
        if (key.empty() || key.size() > World::kMaxStoreKey) return false;
        if (!value) { if (world.store.erase(key) > 0) { world_dirty = true; dirty_store.insert(key); } return true; }
        if (value->size() > World::kMaxStoreValue || (!world.store.count(key) && world.store.size() >= World::kMaxStore)) return false;
        world.store[key] = *value;
        world_dirty = true; dirty_store.insert(key);
        return true;
    }
    bool script_saved(const std::string& key, std::string& value) override {
        auto it = world.store.find(key);
        if (it == world.store.end()) return false;
        value = it->second;
        return true;
    }
    double script_now() override { return static_cast<double>(now_us() - started_us) * 1e-6; }
    // `w`: the world it is of (-1: a script's for everyone, wherever they are).
    bool script_mission_set(const std::string& state, int stage, const std::string& name, const std::string& goal, int w) override {
        const uint64_t now = now_us();
        if (w < -1 || w > 255) return false;
        const int at = w < 0 ? kEverywhere : w;
        Mission& mission = missions[static_cast<size_t>(at)];
        if (state == "start") {
            const Mission& all = missions[kEverywhere];
            if (name.empty() || name.size() > kMaxName || !valid_value(name) || all.state == MissionSt::Running || (mission.state == MissionSt::Running && mission.owner < 0)) return false;
            if (w < 0) for (const Mission& o : missions) if (o.state == MissionSt::Running && o.owner < 0) return false; // a script's own, of one world
            // A script's mission comes before a player's game's: that one is over.
            for (int k = 0; k <= kEverywhere; ++k) {
                Mission& o = missions[static_cast<size_t>(k)];
                if (k != at && w >= 0) continue;
                if (o.state == MissionSt::Running) mission_set(k, o.owner, MissionSt::Over, o.stage, false, o.name, o.goal, now, true);
                if (o.state != MissionSt::None) mission_set(k, o.owner, MissionSt::None, 0, false, "", "", now, true);
            }
            return mission_set(at, -1, MissionSt::Running, 0, false, name, goal, now);
        }
        if (mission.state != MissionSt::Running || mission.owner != -1) return false;
        if (state == "stage") return mission_set(at, -1, MissionSt::Running, static_cast<uint8_t>(std::clamp(stage, 0, 255)), false, mission.name, goal, now);
        return mission_set(at, -1, state == "pass" ? MissionSt::Passed : MissionSt::Failed, mission.stage, false, mission.name, mission.goal, now);
    }
    bool script_mission(MissionInfo& info, int w) override {
        if (w < -1 || w > 255) return false;
        const Mission* m = &mission_in(static_cast<uint8_t>(std::max(w, 0)));
        if (w < 0 && missions[kEverywhere].state == MissionSt::None) // any: one that runs, the lowest world's first
            for (const Mission& o : missions) if (o.state == MissionSt::Running) { m = &o; break; }
        const Mission& mission = *m;
        if (mission.state == MissionSt::None) return false;
        info.state = mission_word(mission.state); info.name = mission.name; info.goal = mission.goal;
        info.stage = mission.stage; info.owner = mission.owner; info.cutscene = mission.cut;
        info.world = m == &missions[kEverywhere] ? -1 : static_cast<int>(m - missions.data());
        return true;
    }

    bool script_set_world(int id, int to) override { return set_world(id, to, now_us()); }
    bool script_world_keep(int world_n, bool on) override {
        if (world_n < 0 || world_n > 255) return false;
        kept_worlds.set(static_cast<size_t>(world_n), on);
        return true;
    }
    bool script_mark_set(int id, const std::string& kind, Vec3 pos, float radius, const std::string& label, int in_world, int only) override {
        const MarkKind k = kind == "point" ? MarkKind::Point : kind == "area" ? MarkKind::Area : kind == "use" ? MarkKind::Use : MarkKind::None;
        return k != MarkKind::None && mark_set(id, k, pos, radius, label, in_world, only);
    }
    bool script_mark_clear(int id) override { return mark_clear(id); }
    int script_thing_create(const std::string& kind, uint64_t model, Vec3 pos, float heading, int in_world) override {
        if (kind != "vehicle" && kind != "ped") return -1;
        return thing_create(kind == "vehicle" ? Kind::Vehicle : Kind::Ped, model, pos, heading, in_world, now_us());
    }
    bool script_thing_remove(int id) override { return thing_remove(id, now_us()); }
    std::vector<ThingInfo> script_things() override {
        std::vector<ThingInfo> all;
        for (size_t i = thing0(); i < owned.size(); ++i) {
            const Owned& e = owned[i];
            if (e.active) all.push_back({e.sid, e.b.meta.kind == Kind::Vehicle ? "vehicle" : "ped", e.b.meta.model, e.b.pos, e.b.heading, e.world});
        }
        return all;
    }

    void drop(int slot, bool notify, Bye why = Bye::Gone) {
        Client& c = clients[static_cast<size_t>(slot)];
        if (!c.active) return;
        if (notify) send_sealed(c, buf, encode_bye(c.token, why, buf, sizeof buf));
        const uint64_t now = now_us();
        // Its car stays: the one it left parked, or the one it sat at the wheel of. (Not that of a
        // player here only a moment: joining and leaving over and over would leave cars anywhere.)
        const bool stayed = played_long(c, now);
        if (Owned& left = owned[static_cast<size_t>(slot) * kMaxOwned + kParkedK]; left.active) {
            const uint16_t sid = left.sid;
            const Body was = left.b;
            remove_at(static_cast<size_t>(slot) * kMaxOwned + kParkedK, now, stayed); // its id goes on with the car, or it is gone
            if (stayed) orphan(sid, was, was.meta.model, now, c.world, c.name);
        }
        if (stayed) let_left_car_stand(c, now); // it got out a moment ago: its game had no time to list the car
        if (c.car_sid != kNoLink) {
            if (stayed) orphan(c.car_sid, c.b, c.car_model, now, c.place_world, c.name);
            else { tombs.push_back({c.car_sid, static_cast<uint8_t>(sid_gen[c.car_sid] & 7), now + 500'000}); free_sid(c.car_sid); }
            c.car_sid = kNoLink;
        }
        if (const std::string hk = hurt_key(c); !hk.empty() && !c.dead && c.health >= 100) recent_hurt.erase(hk);
        else if (!hk.empty()) recent_hurt[hk] = {c.dead ? 0 : c.health, now + 60'000'000};
        for (Mark& m : marks) if (m.kind != MarkKind::None && m.only == slot) forget_mark(m); // what was shown to it alone
        if (c.left_sid != kNoLink) { free_sid(c.left_sid); c.left_sid = kNoLink; }
        remove_all_owned(slot, now);
        remember(c, now);
        const std::string name = c.name;
        for (int w = 0; w < kEverywhere; ++w) {
            Mission& mission = missions[static_cast<size_t>(w)];
            if (mission.owner != slot) continue;
            if (mission.state == MissionSt::Running) mission_set(w, slot, MissionSt::Failed, mission.stage, false, mission.name, "its host left", now, true);
            mission.owner = -1; // whoever takes this place next is not its owner
        }
        const bool was_host = slot == host;
        by_addr.erase(c.addr);
        c = Client{};
        player_count--;
        eviews[static_cast<size_t>(slot)].clear();
        for (int i = 0; i < cfg.max_players; ++i) {
            views[static_cast<size_t>(i) * cfg.max_players + slot] = View{};
            views[static_cast<size_t>(slot) * cfg.max_players + i] = View{};
            if (clients[static_cast<size_t>(i)].active) queue_rel(clients[static_cast<size_t>(i)], RelKind::PlayerLeft, static_cast<uint16_t>(slot), "");
        }
        std::erase_if(signals, [&](const auto& s) { return s.second.from == slot; }); // what it signalled goes with it
        if (was_host) { host = -1; if (why != Bye::Closing) elect_host(now); }
        if (why != Bye::Closing) logf("%s left (player %d), %d here", name.c_str(), slot, player_count);
        later("leave", {slot, name});
    }

    void on_connect(const Addr& from, const uint8_t* raw, size_t len, uint64_t now) {
        Reader r(raw, len);
        Msg type;
        ConnectMsg m;
        if (!parse_header(r, type) || !decode_connect_clear(m, r)) { stats.bad_packets++; return; }
        if (m.cookie != cookie(from, m.nonce, bucket(now)) && m.cookie != cookie(from, m.nonce, bucket(now) - 1)) { stats.bad_packets++; return; }
        if (refused(from, now)) { stats.refused_banned++; return; } // banned, or kicked a moment ago: no answer
        if (now - auth_window_us > 1'000'000) { auth_window_us = now; auth_fails = 0; auth_fails_by_ip.clear(); }
        if (kx_budget <= 0) return; // the client asks again in 250 ms
        // Past 200 wrong passwords this second, an address that had one waits; one that had none is still served.
        if (auth_fails) if (auto f = auth_fails_by_ip.find(ip_key(from)); f != auth_fails_by_ip.end() && (f->second >= 10 || auth_fails >= 200)) return;
        // A repeated Connect of a live session (its Welcome was lost) is answered whatever the limits.
        const auto live = by_addr.find(from);
        const bool repeat = live != by_addr.end() && clients[static_cast<size_t>(live->second)].nonce == m.nonce;
        // Joins are limited by address and in all (ServerConfig::join_burst): every join and every
        // leave is told to everyone here, so joining over and over would flood them all.
        const uint64_t group = ip_key(from);
        if (!repeat) {
            if (now - joins_window_us > 1'000'000) { joins_window_us = now; joins_n = 0; }
            if (joins_n >= std::max(cfg.joins_per_s, 1) || (limited(from) && join_tokens(group, now) < 1.0)) { stats.join_limited++; return; } // it asks again
        }
        kx_budget--;
        Session fresh;
        // Our counters start at the wall clock: if this same key ever comes back (a replayed
        // Connect), the new session's counters are far past the old one's, never the same.
        fresh.send_ctr = wall_us();
        uint8_t plain[256];
        if (!derive_key(fresh.key, sk, m.client_pub, m.client_pub, pk, cfg.password)) { stats.bad_packets++; return; }
        size_t n = open(fresh, false, raw, len, kConnectPrefix, plain, sizeof plain);
        if (!n) { stats.bad_auth++; auth_fails++; auth_fails_by_ip[ip_key(from)]++; return; } // a different key: the wrong password
        Reader rn(plain + kConnectPrefix, n - kConnectPrefix);
        if (!decode_connect_name(m, rn)) { stats.bad_packets++; return; }
        auto refuse = [&](Refusal why, std::string_view words = {}) {
            stats.rejected++;
            const size_t k = encode_reject(why, words, buf, sizeof buf);
            send(out, seal(fresh, true, buf, k, kPrefix, out, sizeof out), from);
        };
        // A Connect that made a session before, played back (from anywhere: it opens all the same
        // while its cookie is good), makes none now. Its own client's repeat goes on below.
        const uint64_t connect_id = mix64(keyed_hash64(cookie_key, m.client_pub, 32) ^ mix64(m.nonce));
        const bool same_session = repeat && same_key(clients[static_cast<size_t>(live->second)].sess, fresh);
        bool replay = false;
        if (auto sc = seen_connects.find(connect_id); !same_session && sc != seen_connects.end()) {
            if (sc->second.slot < 0) { // a script turned this very Connect away: its sender has not heard yet
                if (sc->second.from == from && live == by_addr.end()) refuse(Refusal::Script, sc->second.why); else stats.replayed++;
                return;
            }
            const Client& made = clients[static_cast<size_t>(sc->second.slot)];
            if (!(sc->second.from == from) || (made.active && made.token == sc->second.token) || live != by_addr.end()) { stats.replayed++; return; } // (nor a newer session there)
            replay = true;
        }
        std::string ident;
        if (m.has_id) {
            uint8_t text[kIdText];
            id_text(text, pk, m.client_pub, m.nonce);
            if (!id_check(m.id_sig, m.id_pub, text, sizeof text)) { stats.bad_packets++; return; }
            ident = to_hex(m.id_pub, 32);
        }
        // A name whose saved record belongs to a key is that key's alone.
        if (auto sp = world.players.find(m.name); sp != world.players.end() && !sp->second.owner.empty() && sp->second.owner != ident) {
            stats.name_taken++; refuse(Refusal::NameKept); return;
        }
        // And a name in use now is its user's: nobody else speaks under it. The same player
        // back (its key; without one, its address) replaces its old session, which its game
        // has left (a restart, a crash).
        int same_player = -1;
        for (int i = 0; i < cfg.max_players; ++i) {
            const Client& o = clients[static_cast<size_t>(i)];
            if (!o.active || o.name != m.name || o.addr == from) continue;
            if (replay || (ident.empty() ? !o.ident.empty() || ip_key(o.addr) != group : o.ident != ident)) { stats.name_taken++; refuse(Refusal::NameInUse); return; }
            same_player = i;
        }
        int slot = -1;
        bool joined = false;
        if (live != by_addr.end()) {
            slot = live->second; // a repeated Connect: the Welcome was lost
            if (!same_session) { drop(slot, false); slot = -1; }
        }
        if (slot < 0) {
            // One address may hold only so many places (the rest are for everyone else).
            if (limited(from) && cfg.max_per_ip > 0) {
                int here = 0;
                for (int i = 0; i < cfg.max_players; ++i) {
                    const Client& o = clients[static_cast<size_t>(i)];
                    if (o.active && i != same_player && ip_key(o.addr) == group) ++here;
                }
                if (here >= cfg.max_per_ip) { refuse(Refusal::TooMany); return; }
            }
            if (same_player >= 0) drop(same_player, true, Bye::Gone);
            bool untold = false;
            for (int i = 0; i < cfg.max_players && slot < 0; ++i) {
                if (clients[static_cast<size_t>(i)].active) continue;
                if (leaves_queued > 0 && std::any_of(events.begin(), events.end(), [&](const Event& e) { return std::string_view(e.name) == "leave" && e.args[0].i == i; })) { untold = true; continue; }
                slot = i;
            }
            if (slot < 0) { if (!untold) refuse(Refusal::Full); return; } // (it asks again in a moment)
            Client& c = clients[static_cast<size_t>(slot)];
            c = Client{};
            c.active = true; c.addr = from; c.nonce = m.nonce; c.name = m.name; c.ident = ident;
            c.sess = fresh;
            c.token = static_cast<uint32_t>(rng()) | 1u;
            c.last_recv_us = now;
            c.joined_us = now;
            joins_n++;
            if (limited(from)) take_join(group, now);
            seen_connects[connect_id] = {now + 20'000'000, from, slot, c.token, {}}; // the cookie's life at most
            c.b.gen = ++slot_gen[static_cast<size_t>(slot)] & 7; // records of whoever had this slot before are not this player
            by_addr[from] = slot;
            player_count++;
            int left_with = 100;
            if (auto sp = world.players.find(c.name); sp != world.players.end()) {
                const SavedPlayer& was = sp->second;
                left_with = was.health;
                c.has_home = was.has_home; c.home = was.home; c.home_heading = was.home_heading;
                // Back where it was: in world 0, or in one a script keeps open. Any other (a mission's
                // instance, an interior that is no more) has nothing for it: its last place in world 0.
                if (!was.world || kept_worlds.test(was.world)) { c.has_spawn = true; c.spawn = was.pos; c.spawn_heading = was.heading; c.world = c.place_world = was.world; }
                else if (was.has_home) { c.has_spawn = true; c.spawn = was.home; c.spawn_heading = was.home_heading; }
            }
            // Leaving and coming back heals nobody: the health this name left with, and dead if it
            // left dead; nor does coming back under another name (by its key or its address, for a minute).
            if (auto h = recent_hurt.find(hurt_key(c)); h != recent_hurt.end() && !h->first.empty() && now < h->second.until_us) left_with = std::min(left_with, h->second.health);
            c.health = std::clamp(left_with, 0, 100);
            // A script may turn a player away at the door (a handler of `join` that returns false):
            // nobody has been told of it yet, and it leaves nothing behind.
            if (ask("join", {slot}) == -1) {
                const std::string why = clean_text(script->why());
                logf("%s was turned away by a script%s%s", c.name.c_str(), why.empty() ? "" : ": ", why.c_str());
                for (Mark& k : marks) if (k.kind != MarkKind::None && k.only == slot) forget_mark(k);
                by_addr.erase(from);
                c = Client{};
                player_count--;
                eviews[static_cast<size_t>(slot)].clear();
                seen_connects[connect_id] = {now + 20'000'000, from, -1, 0, why};
                refuse(Refusal::Script, why);
                return;
            }
            joined = true;
            stats.peak_players = std::max(stats.peak_players, player_count);
            for (int i = 0; i < cfg.max_players; ++i) {
                Client& o = clients[static_cast<size_t>(i)];
                if (!o.active || i == slot) continue;
                View& theirs = views[static_cast<size_t>(i) * cfg.max_players + slot];
                View& ours = views[static_cast<size_t>(slot) * cfg.max_players + i];
                theirs = View{}; ours = View{};
                theirs.intro = queue_rel(o, RelKind::PlayerJoined, static_cast<uint16_t>(slot), c.name, c.b.gen);
                ours.intro = queue_rel(c, RelKind::PlayerJoined, static_cast<uint16_t>(i), o.name, o.b.gen);
                theirs.wait_intro = ours.wait_intro = true;
            }
            for (const auto& [k, v] : world.vars) queue_rel(c, RelKind::Var, 0, k, 0, 0, v); // the world as it is
            if (mission_in(c.world).state != MissionSt::None) tell_mission(c);
            for (int i = 0; i < kMaxMarks; ++i) if (marks[i].kind != MarkKind::None && marks[i].only < 0) tell_mark(c, i);
            eviews[static_cast<size_t>(slot)].reserve();
            if (c.health <= 0) set_dead(slot, -1, now);
        }
        Client& c = clients[static_cast<size_t>(slot)];
        WelcomeMsg w;
        w.max_street = static_cast<uint8_t>(cfg.entities ? cfg.max_street : 0);
        w.id = static_cast<uint16_t>(slot); w.token = c.token; w.tick_rate = static_cast<uint16_t>(cfg.tick_rate); w.server_time = now;
        w.has_spawn = c.has_spawn; w.spawn = c.spawn; w.spawn_heading = c.spawn_heading;
        send_sealed(c, buf, encode(w, buf, sizeof buf));
        if (joined) logf("%s joined (player %d) from %s, %d here", c.name.c_str(), slot, ip_text(from).c_str(), player_count);
    }

    void on_fire(Client& c, int slot, Reader& r, uint64_t now) {
        FireMsg m;
        if (!decode(m, r) || !mine(c, m.token)) { stats.bad_packets++; return; }
        // A client sends each shot twice, so that one lost packet does not lose it: the copy is dropped here.
        auto same = [](Vec3 x, Vec3 y) { return x.x == y.x && x.y == y.y && x.z == y.z; };
        for (const auto& f : c.fired) if (f.view && f.view == m.view_time && same(m.origin, f.from) && same(m.dir, f.dir)) return;
        if (!within_rate(c, now) || !current(c, m.token) || !c.b.has_state || c.dead || c.away) return; // the dead do not shoot
        if (now - std::min(now, c.last_fire_us) < 50'000) { stats.rate_limited++; return; } // 20 shots a second at most
        c.last_fire_us = now;
        if (shot_count == static_cast<int>(std::size(shots))) { stats.rate_limited++; return; }
        float len = m.dir.length();
        if (!world_pos(m.origin) || !std::isfinite(len) || len < 1e-3f) { stats.violations++; return; }
        Vec3 dir = m.dir * (1.0f / len);
        // Judge the shot against the moment the shooter saw, but never more than 300 ms back:
        // a bigger rewind would let a slow connection shoot at the distant past.
        uint64_t t = std::clamp<uint64_t>(m.view_time, now > 300'000 ? now - 300'000 : 0, now);
        // Fired from where the shooter is: its newest state, give or take how far it moves in a
        // packet's time (the moment it saw, above, is for its targets: it was moving since).
        Vec3 from;
        // (How fast that is, is taken from where it has been, not from what it says.)
        Vec3 was;
        const float moved = position_at(c, now > 250'000 ? now - 250'000 : 0, was) ? (c.b.pos - was).length() * 4.0f : 0.0f;
        const float slack = 5.0f + std::min(moved, c.b.vel.length()) * 0.15f;
        if ((m.origin - c.b.pos).length2() > slack * slack && (!position_at(c, t, from) || (m.origin - from).length2() > 25.0f)) { stats.violations++; return; }
        stats.shots++;
        c.shot_us = now;
        c.fired[c.fired_n++ % 4] = {m.view_time ? m.view_time : 1, m.origin, m.dir};
        // What stopped the bullet in the shooter's game stops it here. A wall of the map is where it
        // is in every game: whoever is hit is in front of it. Anything else (a car, the body itself)
        // may stand a little differently here: a metre to spare.
        const float said = static_cast<float>(m.reach_cm) * 0.01f;
        const float range = m.reach_cm ? std::min(cfg.fire_range, said + (m.wall ? 0.02f : 1.0f)) : cfg.fire_range;
        int best = -1;
        float best_in = 0, best_to = 0;
        for (int i = 0; i < cfg.max_players; ++i) {
            const Client& o = clients[static_cast<size_t>(i)];
            if (i == slot || !o.active || !o.b.has_state || o.dead || o.transit || o.world != c.world || shielded(o, now)) continue;
            // The moment of the picture; for someone who was drawn a moment late, that much before it
            // (at most 200 ms, on top of the 300 above: it is how it is drawn, not a slow connection).
            uint64_t then = t;
            for (int k = 0; k < m.late_n; ++k) if (m.late[k].id == i) {
                const uint64_t by = std::min<uint64_t>(m.late[k].by * 2'000u, 200'000);
                const uint64_t drawn = m.view_time - std::min(m.view_time, by);
                then = std::clamp(drawn, now > 300'000 + by ? now - 300'000 - by : 0, now);
                break;
            }
            Vec3 p;
            if (!position_at(o, then, p)) continue;
            float reach = range + 2.0f;
            if ((p - m.origin).length2() > reach * reach) continue;
            // A body is a capsule around the reported position (its middle): standing, 1.8 m tall
            // and 0.4 m in radius; behind cover, the lower half; on the ground, low and wide;
            // in a seat, what shows above the door.
            // `core`: the capsule is wider than the body in it. What stops a bullet before it is this
            // near the middle line stood in front of the body; what it leans on does not.
            float lo = -0.9f, hi = 0.9f, rad = 0.4f, core = 0.25f;
            // (As it was at the moment of the picture: who drops or gets into a car while the bullet
            // is on its way was still standing for the one who fired. A walker drawn late is late in
            // its place only, its posture is shown as soon as it is heard.)
            const Pose pose = pose_at(o, t);
            if (pose == Pose::Seated) { lo = -0.4f; hi = 0.6f; rad = core = 0.45f; }
            else if (pose == Pose::Lying) { lo = -0.9f; hi = -0.5f; rad = core = 0.6f; }
            else if (pose == Pose::Covered) { hi = 0.0f; }
            float in = 0, mid = 0;
            if (!ray_meets(m.origin, dir, std::max(range, 0.0f) + 1.0f, {p.x, p.y, p.z + lo}, {p.x, p.y, p.z + hi}, rad, in, mid)) continue;
            const float to = std::max(in, mid - core); // at the body itself
            if ((m.wall ? to : in) > range || (best >= 0 && in >= best_in)) continue;
            best = i; best_in = in; best_to = to;
        }
        const float reach = std::min(best < 0 ? (m.reach_cm ? std::min(said, cfg.fire_range) : range) : best_to, 400.0f);
        if (cfg.fire_range > 0) {
            shot_world[shot_count] = c.world;
            shots[shot_count++] = {static_cast<uint16_t>(slot), c.b.gen, ShotKind::Bullet, 0, 0, m.weapon, m.origin, dir, static_cast<uint16_t>(std::max(1.0f, std::round(reach * 10.0f)))};
        }
        if (best < 0) return;
        // (The others are asked about the way to the body itself, and no further: it may lean on a wall.)
        strike(best, slot, cfg.hit_damage, false, (m.origin - c.b.pos).length2() > 4.0f ? c.b.pos + Vec3{0, 0, 0.6f} : m.origin, m.origin + dir * best_to, now);
    }

    // ---- walls --------------------------------------------------------------------
    // The server has no map; the games have. A hit waits for what the games of up to three
    // others near it say (not the one who shot, nor the one who is hit: each has a side), a
    // round trip and a frame or two. Most of those who answer say there is a wall: it did not
    // happen. Nobody there to ask, no answer in time, or as many for as against: it did, on
    // the shooter's word (what stopped a bullet in its own game has stopped it already). For
    // a blast the one who threw it is asked too when nobody else is there: an honest game's
    // blast does not go through walls then.
    // All of it is of one world: who is moved to another one meanwhile is no longer hit or heard.
    // The questions come out of the same budget as all else a client is sent (ask_bytes).
    struct Doubt {
        uint32_t id = 0;
        int slot = -1, victim = -1;
        uint32_t slot_token = 0, victim_token = 0;
        uint8_t life = 0, epoch = 0, slot_epoch = 0;
        int amount = 0, n = 0;
        LookMsg look;
        uint64_t since_us = 0, until_us = 0, asked_us = 0, again_us = 0;
        struct Witness { int slot = -1; uint32_t token = 0; uint8_t epoch = 0; bool said = false; Sight saw = Sight::Unknown; } w[3];
    };
    std::vector<Doubt> doubts;
    uint32_t doubt_id = 0;
    static constexpr size_t kMaxDoubts = 512, kWallTimes = 100'000;
    enum class Can : uint8_t { No, Busy, Yes };
    Can can_look(Client& c, const LookMsg& m, uint8_t in_world, uint64_t now) const {
        const float far2 = cfg.witness_m * cfg.witness_m;
        if (!c.active || !c.b.has_state || c.away || c.transit || c.world != in_world || c.ready.kind != ClientKind::Game || c.ready.off) return Can::No;
        if (!(c.ready.on & c.ready.can & ~c.ready.lost & kAbleRays)) return Can::No;
        if ((c.b.pos - m.from).length2() > far2 || (c.b.pos - m.to).length2() > far2) return Can::No; // the map there may not be loaded in its game
        if (now - c.look_window_us > 1'000'000) { c.look_window_us = now; c.look_n = 0; }
        return c.look_n < 60 ? Can::Yes : Can::Busy;
    }
    void strike(int victim, int slot, int amount, bool blast, Vec3 from, Vec3 to, uint64_t now) {
        const Client& c = clients[static_cast<size_t>(slot)];
        const Client& v = clients[static_cast<size_t>(victim)];
        Doubt d;
        d.look = {0, from, to, blast};
        // Nobody asked is counted too, by why: a hit that went round the question is not an answered one.
        const bool near_it = !blast && (to - from).length2() <= 1.0f, full = doubts.size() >= kMaxDoubts;
        if (cfg.walls && near_it) stats.walls_near++;
        else if (cfg.walls && full) stats.walls_full++;
        else if (cfg.walls && world_pos(from) && world_pos(to)) {
            bool busy = false;
            float dist[3] = {};
            auto as_witness = [&](int i) { const Client& o = clients[static_cast<size_t>(i)]; return Doubt::Witness{i, o.token, o.epoch, false, Sight::Unknown}; };
            for (int i = 0; i < cfg.max_players; ++i) {
                Client& o = clients[static_cast<size_t>(i)];
                if (i == slot || i == victim) continue;
                if (const Can can = can_look(o, d.look, v.world, now); can != Can::Yes) { busy |= can == Can::Busy; continue; }
                const float at = (o.b.pos - to).length2();
                int k = std::min(d.n, 3);
                for (; k > 0 && dist[k - 1] > at; --k) if (k < 3) { dist[k] = dist[k - 1]; d.w[k] = d.w[k - 1]; } // the nearest three
                if (k >= 3) continue;
                dist[k] = at; d.w[k] = as_witness(i);
                d.n = std::min(d.n + 1, 3);
            }
            if (!d.n && blast && can_look(clients[static_cast<size_t>(slot)], d.look, v.world, now) == Can::Yes) d.w[d.n++] = as_witness(slot);
            if (!d.n) (busy ? stats.walls_busy : stats.walls_alone)++;
        }
        if (!d.n) { stats.hits++; hurt(victim, slot, amount, now); return; }
        stats.walls_asked++;
        if (++doubt_id == 0) ++doubt_id;
        d.id = d.look.id = doubt_id;
        d.slot = slot; d.victim = victim; d.slot_token = c.token; d.victim_token = v.token;
        d.life = v.life; d.epoch = v.epoch; d.slot_epoch = c.epoch; d.amount = amount; d.since_us = now;
        uint64_t way = 0;
        for (int k = 0; k < d.n; ++k) { Client& o = clients[static_cast<size_t>(d.w[k].slot)]; ++o.look_n; way = std::max(way, o.delay_us); }
        d.until_us = now + std::clamp<uint64_t>(2 * way + 120'000, 150'000, 400'000); // there and back, and a slow frame
        d.again_us = std::clamp<uint64_t>(2 * way + 30'000, 50'000, 150'000);          // not before an answer could be here
        ask(d, now);
        doubts.push_back(d);
    }
    void ask(Doubt& d, uint64_t now) {
        d.asked_us = now;
        uint8_t b[64];
        const size_t n = encode(d.look, b, sizeof b);
        for (int k = 0; k < d.n; ++k) {
            Client& o = clients[static_cast<size_t>(d.w[k].slot)];
            if (d.w[k].said || !o.active || o.token != d.w[k].token || o.epoch != d.w[k].epoch || o.transit) continue;
            // At most a quarter of a tick's budget goes on questions (or one of them); one there is no room for is
            // asked the next time round, if it still matters then.
            if (o.ask_bytes && o.ask_bytes + n + kPrefix + kSealOverhead > tick_budget() / 4) { stats.looks_held++; continue; }
            const size_t before = o.tick_bytes;
            send_sealed(o, b, n);
            o.ask_bytes += o.tick_bytes - before;
            stats.looks_sent++;
        }
    }
    void on_saw(Client& c, int slot, Reader& r, uint64_t now) {
        SawMsg m;
        if (!decode(m, r) || !mine(c, m.token)) { stats.bad_packets++; return; }
        if (!current(c, m.token)) return; // said of the world it was in before
        for (size_t i = 0; i < doubts.size(); ++i) {
            Doubt& d = doubts[i];
            if (d.id != m.id) continue;
            for (int k = 0; k < d.n; ++k)
                if (d.w[k].slot == slot && d.w[k].token == c.token && d.w[k].epoch == c.epoch && !d.w[k].said) { d.w[k].said = true; d.w[k].saw = m.saw; settle(i, now); break; }
            return;
        }
    }
    // Decides it, if it can be: true when it is gone from the list.
    bool settle(size_t i, uint64_t now) {
        const Doubt d = doubts[i];
        const auto forget = [&] { doubts[i] = doubts.back(); doubts.pop_back(); };
        const Client& c = clients[static_cast<size_t>(d.slot)];
        const Client& v = clients[static_cast<size_t>(d.victim)];
        // Either may have left meanwhile or been moved to another world, or the one who was hit died.
        if (!c.active || c.token != d.slot_token || c.epoch != d.slot_epoch || !v.active || v.token != d.victim_token || v.life != d.life || v.epoch != d.epoch || v.dead || v.transit) {
            stats.walls_moved++;
            forget();
            return true;
        }
        int walls = 0, open = 0, waits = 0, silent = 0;
        for (int k = 0; k < d.n; ++k) {
            const Client& o = clients[static_cast<size_t>(d.w[k].slot)];
            if (d.w[k].said) { walls += d.w[k].saw == Sight::Wall; open += d.w[k].saw == Sight::Open; }
            else if (o.active && o.token == d.w[k].token && o.epoch == d.w[k].epoch) { ++waits; ++silent; } // (who has gone elsewhere is not waited for)
        }
        if (waits && now < d.until_us && walls <= open + waits && open < walls + waits) return false; // those still to answer could turn it
        forget();
        if (now >= d.until_us) stats.looks_unanswered += static_cast<uint64_t>(silent);
        if (stats.wall_us.size() < kWallTimes) stats.wall_us.push_back(static_cast<uint32_t>(now - d.since_us));
        if (!walls && !open) stats.walls_unseen++;
        if (walls > open) { stats.walls_stopped++; return true; }
        stats.hits++;
        hurt(d.victim, d.slot, d.amount, now);
        return true;
    }
    void settle_all(uint64_t now) {
        for (size_t i = 0; i < doubts.size();) {
            if (settle(i, now)) continue;
            if (now - doubts[i].asked_us >= doubts[i].again_us) ask(doubts[i], now);
            ++i;
        }
    }

    // Takes `amount` of a player's health for `slot`'s shot or blast: both are told, at 0 it is dead.
    void hurt(int victim, int slot, int amount, uint64_t now) {
        Client& c = clients[static_cast<size_t>(slot)];
        Client& v = clients[static_cast<size_t>(victim)];
        const auto damage = static_cast<uint8_t>(std::clamp(amount, 0, v.health));
        if (damage) { v.health -= damage; v.last_hit_us = now; v.hurt = static_cast<uint16_t>(v.hurt + damage); } // (every snapshot says `hurt`: no lost event loses damage)
        const auto hp = static_cast<uint8_t>(v.health);
        queue_rel(c, RelKind::Hit, static_cast<uint16_t>(victim), "", static_cast<uint16_t>(slot), hp, {}, damage, v.life);
        queue_rel(v, RelKind::Hit, static_cast<uint16_t>(victim), "", static_cast<uint16_t>(slot), hp, {}, damage, v.life);
        later("hit", {slot, victim, static_cast<int>(hp)});
        if (cfg.hit_damage > 0 && v.health == 0) set_dead(victim, slot, now);
    }

    // That a projectile ended, to everyone near enough to have seen it fly: an event of its own,
    // said until it is acknowledged (for a second, then it is nobody's news).
    void tell_end(int slot, const ProjectileMsg& m) {
        const Client& c = clients[static_cast<size_t>(slot)];
        for (int i = 0; i < shot_count;) { // a step of its flight that was to go out with this tick would bring it back
            if (shots[i].kind != ShotKind::Flying || shots[i].shooter != slot || shots[i].pid != m.pid) { ++i; continue; }
            --shot_count;
            shots[i] = shots[shot_count]; shot_world[i] = shot_world[shot_count];
        }
        uint8_t body_[kShotBody];
        Writer w(body_, sizeof body_);
        put_shot_body(w, m.kind, m.pid, m.aux, m.weapon, m.pos, {});
        const float range = std::min(cfg.interest_radius, 200.0f);
        for (int i = 0; i < cfg.max_players; ++i) {
            Client& v = clients[static_cast<size_t>(i)];
            if (i == slot || !v.active || !v.b.has_state || v.transit || v.world != c.world || (m.pos - v.b.pos).length2() >= range * range) continue;
            const View& vw = views[static_cast<size_t>(i) * cfg.max_players + slot];
            if (vw.wait_intro && !introduced(v, vw.intro)) continue;
            queue_rel(v, RelKind::ShotEnd, static_cast<uint16_t>(slot), {}, c.b.gen, v.epoch, {reinterpret_cast<const char*>(body_), w.size()});
        }
    }

    // A thrown or launched thing of this client's game: where it is, or that it ended (and
    // with what explosion). The others are shown it. An explosion takes the health of the
    // other players near it, most at its middle and none at blast_radius, if the thing was
    // seen flying first and blew up near where it last was; two a second at most. The
    // server has no map, so a wall does not shield. What it does to its thrower is for the
    // thrower's own game to say (it reports itself dead, like a fall).
    void on_projectile(Client& c, int slot, Reader& r, uint64_t now) {
        ProjectileMsg m;
        if (!decode(m, r) || !mine(c, m.token)) { stats.bad_packets++; return; }
        if (!within_rate(c, now)) return;
        // An end is said until it is answered, and each copy is answered the same. It is heard
        // whatever came before or after it: the order of packets says nothing of what blew up.
        const bool end = is_end(m.kind);
        if (end) {
            if (const auto* said = c.ends.find(m.seq)) { answer(c, Answered::Projectile, m.seq, said->result); return; }
            if (c.ends.past(m.seq)) return;
        }
        auto done = [&](bool taken) { if (end) { c.ends.put(m.seq, taken ? 0 : 1); answer(c, Answered::Projectile, m.seq, taken ? 0 : 1); } };
        // (What a player threw goes on without it: dead or loading, the end of it still counts.)
        if (!current(c, m.token) || !c.b.has_state || (!end && (c.dead || c.away))) { done(false); return; }
        Client::Flew* flew = nullptr;
        for (auto& f : c.flew) if (f.pid == m.pid && f.us) flew = &f;
        const auto over = std::find_if(std::begin(c.ended), std::end(c.ended), [&](const auto& o) { return o.seq && o.pid == m.pid; });
        // The first that is heard of a thing, whatever it is, says where and when it was launched:
        // at the hand that threw it then, and it has flown no faster than anything flies since.
        // What has no such beginning is neither shown nor scored: the others see what counts.
        // (Not for one that has ended: a late packet of its flight does not launch it again.)
        bool refused = false;
        if (!flew && !(over != std::end(c.ended) && (end || static_cast<int32_t>(m.seq - over->seq) <= 0))) {
            const uint64_t ago = static_cast<uint64_t>(m.age_ms) * 1000;
            Vec3 hand = c.b.pos, then;
            bool by_hand = (m.from - hand).length2() <= 30.0f * 30.0f;
            if (!by_hand && ago < 1'000'000 && position_at(c, now - std::min(now, ago + c.delay_us), then)) by_hand = (m.from - then).length2() <= 30.0f * 30.0f;
            if (m.age_ms != kNoAge && by_hand && ago <= 10'000'000 && (m.pos - m.from).length() <= 10.0f + 300.0f * static_cast<float>(ago) * 1e-6f &&
                (m.pos - c.b.pos).length2() <= 150.0f * 150.0f) {
                flew = &*std::min_element(std::begin(c.flew), std::end(c.flew), [](const auto& a, const auto& b) { return a.us < b.us; });
                *flew = {m.pid, m.from, std::max<uint64_t>(now - std::min(now, ago), 1)};
            } else refused = true;
        }
        if (!end) {
            if (c.projectile_seq && static_cast<int32_t>(m.seq - c.projectile_seq) <= 0) return;
            if (over != std::end(c.ended) && static_cast<int32_t>(m.seq - over->seq) <= 0) return; // it has ended since: a late packet of its flight
            c.projectile_seq = m.seq;
            if (now - c.projectile_us < 30'000) { stats.rate_limited++; return; }
            c.projectile_us = now;
            if (refused || !flew) { stats.violations++; return; }
            // It flies no faster than anything flies, from where it was last.
            if ((m.pos - flew->pos).length() > 10.0f + 300.0f * static_cast<float>(now - flew->us) * 1e-6f) { stats.violations++; return; }
            // (What lies still or sticks to something stays where it is, however far its thrower goes.)
            const bool rests = (m.pos - flew->pos).length2() <= 3.0f * 3.0f;
            if (!rests && (m.pos - c.b.pos).length2() > 150.0f * 150.0f) { stats.violations++; return; }
            *flew = {m.pid, m.pos, now};
            if (shot_count < static_cast<int>(std::size(shots))) {
                shot_world[shot_count] = c.world;
                shots[shot_count++] = {static_cast<uint16_t>(slot), c.b.gen, m.kind, m.pid, m.aux, m.weapon, m.pos, m.vel, 0};
            }
            return;
        }
        if (over != std::end(c.ended) && !flew) { done(true); return; } // said already, under another number: a thing ends once
        if (now - c.end_window_us > 1'000'000) { c.end_window_us = now; c.end_n = 0; }
        if (++c.end_n > 8) { stats.rate_limited++; return; } // (no answer: it is said again in a moment)
        (over != std::end(c.ended) ? *over : c.ended[c.ended_n++ % std::size(c.ended)]) = {m.pid, m.seq};
        if (!flew) { stats.violations++; done(false); return; } // it never began: nobody has seen it
        bool taken = true;
        if ((m.pos - c.b.pos).length2() > 150.0f * 150.0f && (m.pos - flew->pos).length2() > 3.0f * 3.0f) {
            stats.violations++;
            m.kind = ShotKind::Lost; m.aux = 0; m.pos = flew->pos; taken = false; // the others still have it in the air: it goes
        }
        done(taken);
        // It blew where it could have flown to since it was last seen: no faster than anything flies.
        const bool flown = now - flew->us < 30'000'000 && (m.pos - flew->pos).length() <= std::min(60.0f, 10.0f + 290.0f * static_cast<float>(now - flew->us) * 1e-6f);
        flew->us = 0;
        tell_end(slot, m);
        if (m.kind == ShotKind::Exploded && flown) { c.blast_us = now; c.blast_pos = m.pos; } // what it may say this hurt (on_harm)
        if (m.kind != ShotKind::Exploded || !flown || cfg.hit_damage <= 0 || cfg.blast_damage <= 0 || cfg.blast_radius <= 0) return;
        if (now - c.blast_window_us > 1'000'000) { c.blast_window_us = now; c.blast_n = 0; }
        if (++c.blast_n > 2) { stats.rate_limited++; return; }
        stats.blasts++;
        for (int i = 0; i < cfg.max_players; ++i) {
            Client& v = clients[static_cast<size_t>(i)];
            if (i == slot || !v.active || !v.b.has_state || v.dead || v.transit || v.world != c.world || shielded(v, now)) continue;
            const float d = (v.b.pos - m.pos).length();
            if (d >= cfg.blast_radius) continue;
            const int amount = static_cast<int>(std::lround(static_cast<float>(cfg.blast_damage) * (1.0f - d / cfg.blast_radius)));
            if (amount > 0) strike(i, slot, amount, true, m.pos + Vec3{0, 0, 0.4f}, v.b.pos, now); // (from a hand above the ground it lies on)
        }
    }

    // ---- the session's mission ----------------------------------------------------
    static const char* mission_word(MissionSt s) {
        return s == MissionSt::Running ? "running" : s == MissionSt::Passed ? "passed" : s == MissionSt::Failed ? "failed" : s == MissionSt::Over ? "over" : "none";
    }
    static std::string mission_where(int w) { return w == kEverywhere ? std::string("everywhere") : "in world " + std::to_string(w); }
    void tell_mission(Client& c) {
        const Mission& mission = mission_in(c.world);
        queue_rel(c, RelKind::Mission, mission.owner < 0 ? kNoLink : static_cast<uint16_t>(mission.owner), mission.name, mission.serial,
                  static_cast<uint8_t>(static_cast<uint8_t>(mission.state) | (mission.cut ? kMissionCut : 0)), mission.goal, mission.stage, c.epoch);
    }
    // One mission at a time in world `w`, kept here: whoever started it (a player's game, or a script:
    // owner -1) is the only one heard until it ends. `force`: the server's own doing.
    bool mission_set(int w, int owner, MissionSt st, uint8_t stage, bool cut, const std::string& name_, const std::string& goal, uint64_t now, bool force = false) {
        Mission& mission = missions[static_cast<size_t>(w)];
        const std::string name = name_; // (may be this mission's own)
        const bool running = mission.state == MissionSt::Running;
        if (running && mission.owner != owner && !force) return false;
        if (!running) {
            if (st != MissionSt::Running) {
                if (st == MissionSt::None && mission.state != MissionSt::None && (force || mission.owner == owner)) { mission.state = MissionSt::None; mission.cut = false; mission_told(w); }
                return st == MissionSt::None;
            }
            if (++mission_serial == 0) ++mission_serial;
            mission.serial = mission_serial;
            mission.owner = owner;
            mission.owner_token = owner >= 0 ? clients[static_cast<size_t>(owner)].token : 0;
            mission.heard_us = now;
            mission.name = !name.empty() && name.size() <= kMaxName && valid_value(name) ? name : std::string("mission");
            mission.state = MissionSt::None; mission.stage = 0; mission.cut = false; mission.goal.clear();
        }
        const std::string text = clean_text(goal);
        if (st == MissionSt::None) st = MissionSt::Over;
        if (st != MissionSt::Running) cut = false;
        if (mission.state == st && mission.stage == stage && mission.cut == cut && mission.goal == text) return true;
        mission.state = st; mission.stage = stage; mission.cut = cut; mission.goal = text;
        if (st != MissionSt::Running) mission.ended_us = now;
        mission_told(w);
        return true;
    }
    void mission_told(int w) {
        const Mission& mission = missions[static_cast<size_t>(w)];
        for (Client& c : clients) if (c.active && (w == kEverywhere || c.world == w)) tell_mission(c);
        logf("mission '%s' (%s, %s): %s, part %d%s%s%s", mission.name.c_str(), mission.owner < 0 ? "a script's" : clients[static_cast<size_t>(mission.owner)].name.c_str(), mission_where(w).c_str(),
             mission_word(mission.state), mission.stage, mission.cut ? ", in a cutscene" : "", mission.goal.empty() ? "" : ": ", mission.goal.c_str());
        later("mission", {mission_word(mission.state), mission.name, static_cast<int>(mission.stage), mission.owner >= 0 ? ScriptArg(mission.owner) : ScriptArg(), w == kEverywhere ? ScriptArg() : ScriptArg(w)});
    }
    // Player `slot` went from one world to another: it is shown the mission there. One its own game
    // runs goes with it (its game goes on running it); where another runs already, it is over.
    void mission_follows(int slot, uint8_t from, uint8_t to, uint64_t now) {
        Mission& m = missions[from];
        if (m.state == MissionSt::Running && m.owner == slot) {
            if (missions[to].state == MissionSt::Running) mission_set(from, slot, MissionSt::Over, m.stage, false, m.name, "its host went where another one runs", now, true);
            else {
                missions[to] = std::exchange(m, Mission{});
                missions[to].heard_us = now;
                for (Client& c : clients) if (c.active && c.world == from) tell_mission(c);
                mission_told(to); // (the one who moved is in it already)
                return;
            }
        }
        tell_mission(clients[static_cast<size_t>(slot)]);
    }
    void on_mission(Client& c, int slot, Reader& r, uint64_t now) {
        MissionMsg m;
        if (!decode(m, r) || !mine(c, m.token)) { stats.bad_packets++; return; }
        if (!within_rate(c, now)) return;
        c.last_recv_us = now;
        if (!cfg.mission_entities || !c.b.has_state || !current(c, m.token)) return; // (said before it was moved: it says it again)
        if (c.mission_seq && static_cast<int32_t>(m.seq - c.mission_seq) <= 0) return;
        c.mission_seq = m.seq;
        if (now - c.mission_window_us > 1'000'000) { c.mission_window_us = now; c.mission_n = 0; }
        if (++c.mission_n > 5) { stats.rate_limited++; return; }
        if (missions[kEverywhere].state == MissionSt::Running) return; // a script's, for everyone
        Mission& mission = missions[c.world];
        if (mission.state != MissionSt::Running && static_cast<MissionSt>(m.state & 7) != MissionSt::Running) return; // nothing of its to end
        if (mission.state == MissionSt::Running && mission.owner == slot) mission.heard_us = now; // (its game says it again every few seconds)
        mission_set(c.world, slot, static_cast<MissionSt>(m.state & 7), m.stage, (m.state & kMissionCut) != 0, m.name, m.goal, now);
    }

    void on_chat(Client& c, int slot, Reader& r, uint64_t now) {
        ChatMsg m;
        if (!decode(m, r) || !mine(c, m.token)) { stats.bad_packets++; return; }
        if (!within_rate(c, now) || !c.b.has_state) return;
        if (c.chat_seq && static_cast<int32_t>(m.seq - c.chat_seq) <= 0) return;
        c.chat_seq = m.seq; // a retry has the same outcome, including a script's veto
        // The sender is always told what became of the line, on the reliable lane.
        auto result = [&](ChatEnd how, int missed = 0) { queue_rel(c, RelKind::ChatResult, static_cast<uint16_t>(missed), "", static_cast<uint16_t>(m.seq), static_cast<uint8_t>(how)); };
        if (now - c.last_chat_us < 1'000'000 || now - last_chat_us < 125'000) { stats.rate_limited++; result(ChatEnd::TooFast); return; }
        c.last_chat_us = last_chat_us = now;
        if (ask("chat", {slot, m.text}) == -1) { result(ChatEnd::Refused); return; }
        char line[kMaxText];
        const size_t prefix = c.name.size() + 2;
        std::memcpy(line, c.name.data(), prefix - 2);
        std::memcpy(line + prefix - 2, ": ", 2);
        std::memcpy(line + prefix, m.text.data(), m.text.size());
        // Its own lane: chat holds up nothing else. A player with too many lines waiting already
        // is passed over, and that is said: to the sender, and to the operator.
        int missed = 0;
        for (Client& o : clients) {
            if (!o.active) continue;
            if (o.rel[kLaneChat].size() < 32) { queue_rel(o, RelKind::Text, 0, "", 0, 0, {line, prefix + m.text.size()}); continue; }
            ++missed; ++o.chat_missed; stats.chat_missed++;
            if (now - o.chat_missed_log_us > 60'000'000) { o.chat_missed_log_us = now; logf("%s is not sent chat: too many lines wait for it already (%llu missed so far)", o.name.c_str(), static_cast<unsigned long long>(o.chat_missed)); }
        }
        result(ChatEnd::Sent, missed); // taken by the server; nobody has said they read it
    }

    // Batch visuals for each viewer on the tick. Only the server gives a shot
    // its shooter and generation. The receiver cannot mistake this for a scoring event.
    void relay_shots(int viewer, size_t budget) {
        const Client& v = clients[static_cast<size_t>(viewer)];
        if (!v.b.has_state || v.transit || !shot_count) return;
        // Tracers are the first thing a full line goes without; what flies goes first.
        auto fits = [&](int count) { return v.tick_bytes + kPrefix + 1 + static_cast<size_t>(count) * kShotSize + kSealOverhead <= budget; };
        ShotsMsg m;
        const float range = std::min(cfg.interest_radius, 150.0f);
        for (int pass = 0; pass < 2; ++pass)
            for (int i = 0; i < shot_count; ++i) {
                const Shot& s = shots[i];
                if ((s.kind == ShotKind::Flying) != (pass == 0)) continue;
                const Client& who = clients[s.shooter];
                if (s.shooter == viewer || !who.active || who.b.gen != s.gen || shot_world[i] != v.world || (s.origin - v.b.pos).length2() >= range * range) continue;
                const View& vw = views[static_cast<size_t>(viewer) * cfg.max_players + s.shooter];
                if (vw.wait_intro && !introduced(v, vw.intro)) continue;
                if (!fits(m.count + 1)) { stats.shed_shots++; continue; }
                m.shots[m.count++] = s;
                if (m.count == kMaxShotsPerMsg) {
                    send_sealed(clients[static_cast<size_t>(viewer)], buf, encode(m, buf, sizeof buf));
                    m.count = 0;
                }
            }
        if (m.count) send_sealed(clients[static_cast<size_t>(viewer)], buf, encode(m, buf, sizeof buf));
    }

    // A client's game hurt a ped another player owns (a pedestrian, a mission's actor). The
    // ped's health is kept here: what is new in the attacker's running total comes off it,
    // every game is shown the result, and the owner's game is told to do it to the real one.
    void on_harm(Client& c, int slot, Reader& r, uint64_t now) {
        HarmMsg m;
        if (!decode(m, r) || !mine(c, m.token)) { stats.bad_packets++; return; }
        if (!within_rate(c, now)) return;
        c.last_recv_us = now;
        if (!cfg.entities || !current(c, m.token) || !c.b.has_state || c.dead || c.away || by_sid[m.id] < 0) return;
        const auto idx = static_cast<size_t>(by_sid[m.id]);
        const int owner = owner_at(idx), k = k_at(idx);
        Owned& e = owned[idx];
        if (owner < 0 || owner == slot || k == kParkedK || !e.active || e.b.gen != m.gen || e.b.meta.kind != Kind::Ped || (e.b.flags & kFlagDead)) return;
        if (clients[static_cast<size_t>(owner)].world != c.world) { stats.violations++; return; }
        const float reach = cfg.fire_range + 20.0f;
        const float d2 = (e.b.pos - c.b.pos).length2();
        if (d2 > reach * reach) { stats.violations++; return; } // not from across the map
        if (now - c.harm_window_us > 1'000'000) { c.harm_window_us = now; c.harm_n = 0; }
        if (++c.harm_n > 40) { stats.rate_limited++; return; }
        // Only what this player did is heard, and only if the server saw it do it: it shot a
        // moment ago, its explosion was near the ped, it is at a wheel beside it, or it stands
        // next to it. What a game cannot put down to its player (its own street, another
        // player's bullet shown there) is not that game's to report: two games that saw the
        // same thing happen would take it off the ped twice.
        bool seen = false;
        switch (m.cause) {
        case Cause::Bullet: seen = c.shot_us && now - c.shot_us < 2'000'000; break;
        case Cause::Blast: seen = c.blast_us && now - c.blast_us < 3'000'000 && near(e.b.pos, c.blast_pos, cfg.blast_radius * 3.0f + 5.0f); break;
        case Cause::Vehicle: seen = (c.b.flags & kFlagVehicle) && c.b.meta.seat == 0 && d2 <= 15.0f * 15.0f; break;
        case Cause::Melee: seen = d2 <= 5.0f * 5.0f; break;
        case Cause::Unknown: break;
        }
        auto who = std::find_if(std::begin(e.harm), std::end(e.harm), [&](const auto& h) { return h.slot == slot && h.token == c.token; });
        if (who == std::end(e.harm)) {
            who = std::find_if(std::begin(e.harm), std::end(e.harm), [&](const auto& h) {
                return h.slot == kNoLink || !clients[h.slot].active || clients[h.slot].token != h.token;
            });
            if (who == std::end(e.harm)) return;
            *who = {c.token, static_cast<uint16_t>(slot), 0};
        }
        if (who->total == kHarmKilled || m.total <= who->total) return; // heard already
        if (!seen) { // not taken, and not owed later either (a kill it may yet earn)
            stats.harm_refused++;
            if (m.total != kHarmKilled) who->total = m.total;
            return;
        }
        const bool kill = m.total == kHarmKilled;
        const int taken = kill ? kHarmKill : m.total - who->total;
        who->total = m.total;
        stats.harms++;
        static const char* const why[] = {"unknown", "bullet", "blast", "vehicle", "melee"};
        if (ask("harm", {slot, owner, kill ? -1 : taken, why[static_cast<int>(m.cause)]}) == -1) return;
        if (e.hp >= 0) {
            e.hp = kill ? 0 : std::max(0, e.hp - taken);
            e.b.meta.look = {}; e.b.meta.look.known = kLookHealth; e.b.meta.look.health = static_cast<uint16_t>(e.hp);
            e.b.meta_ver = ++meta_clock;
            if (e.hp == 0) { e.b.flags |= kFlagDead; e.b.detail = {}; } // dead for everyone now, not when its owner's game gets round to it
        }
        // Told to the owner at the next tick, with whatever else hurt it meanwhile: a crowd
        // shooting one ped is one message to its game, not one per shooter per report.
        if (!e.ph.on) { e.ph = {true, e.cgen, false, 0, slot, false}; if (std::find(harm_dirty.begin(), harm_dirty.end(), idx) == harm_dirty.end()) harm_dirty.push_back(idx); }
        else stats.harm_merged++;
        if (kill) e.ph.kill = true; else e.ph.taken += taken;
        e.ph.attacker = slot; // the last one heard: who it is put down to
    }
    std::vector<size_t> harm_dirty;
    void flush_harm() {
        size_t later_n = 0;
        for (size_t idx : harm_dirty) {
            Owned& e = owned[idx];
            const Owned::PendingHarm ph = e.ph;
            const int owner = owner_at(idx);
            // No room in its owner's queue (it is loading, or its line is bad): kept here, with
            // all that comes to it meanwhile, until there is. Nothing else tells that game: a
            // ped that is dead for everyone would go on living there.
            if (ph.on && e.active && e.cgen == ph.cgen && owner >= 0 && clients[static_cast<size_t>(owner)].active && lane_full(clients[static_cast<size_t>(owner)], kLaneCombat)) {
                if (!e.ph.waits) { e.ph.waits = true; stats.harm_held++; }
                harm_dirty[later_n++] = idx;
                continue;
            }
            e.ph = {};
            if (!ph.on || !e.active || e.cgen != ph.cgen || owner < 0 || !clients[static_cast<size_t>(owner)].active) continue;
            const bool kill = ph.kill || e.hp == 0;
            queue_rel(clients[static_cast<size_t>(owner)], RelKind::Harm, static_cast<uint16_t>(k_at(idx)), "", harm_who(ph.attacker, e.cgen),
                      static_cast<uint8_t>(kill ? kHarmKill : std::clamp(ph.taken, 1, kHarmKill - 1)), {}, 0, e.hp >= 0 ? 1 : 0, static_cast<uint16_t>(std::max(e.hp, 0)));
        }
        harm_dirty.resize(later_n);
    }

    // What a player's game may say for the others, and in what form. The host's: its clock, its
    // weather and names under "host." of its own. Whoever's game runs a world's mission: a jump
    // those in that world are to follow. The rest of the variables are the scripts' and the admin's: a game cannot set them, whatever it sends.
    bool may_set(const std::string& key, const std::string& value, int slot) const {
        auto digits = [](std::string_view v, size_t n) { return v.size() == n && std::all_of(v.begin(), v.end(), [](char ch) { return ch >= '0' && ch <= '9'; }); };
        if (key == "time") { // HH:MM or HH:MM:SS
            if ((value.size() != 5 && value.size() != 8) || value[2] != ':' || (value.size() == 8 && value[5] != ':')) return false;
            const std::string_view v(value);
            if (!digits(v.substr(0, 2), 2) || !digits(v.substr(3, 2), 2) || (value.size() == 8 && !digits(v.substr(6, 2), 2))) return false;
            return std::stoi(value.substr(0, 2)) < 24 && std::stoi(value.substr(3, 2)) < 60 && (value.size() == 5 || std::stoi(value.substr(6, 2)) < 60);
        }
        if (key == "weather")
            return !value.empty() && value.size() <= 8 && std::all_of(value.begin(), value.end(), [](char ch) { return std::isxdigit(static_cast<unsigned char>(ch)) != 0; });
        if (key == "ev.warp") { // "x y z n slot serial": where a mission took the player whose game runs it
            float x = 0, y = 0, z = 0; int n = 0, serial = 0; unsigned who = 0; char tail = 0;
            if (!scan_floats_c(value, x, y, z, n, who, serial, tail)) return false;
            const Vec3 at{x, y, z};
            return at.finite() && std::fabs(x) <= kWorldXY && std::fabs(y) <= kWorldXY && std::fabs(z) <= kWorldZ && who == static_cast<unsigned>(slot) && n >= 0 && runs_mission(slot, serial);
        }
        return key.size() > 5 && key.compare(0, 5, "host.") == 0;
    }
    // "x y z n who serial" with nothing after it, read the same in every locale.
    static bool scan_floats_c(const std::string& v, float& x, float& y, float& z, int& n, unsigned& who, int& serial, char& tail) {
        const char* p = v.c_str();
        const char* end = p + v.size();
        auto skip = [&] { while (p < end && *p == ' ') ++p; };
        auto num_f = [&](float& out) { skip(); auto r = std::from_chars(p, end, out); if (r.ec != std::errc()) return false; p = r.ptr; return true; };
        auto num_i = [&](auto& out) { skip(); auto r = std::from_chars(p, end, out); if (r.ec != std::errc()) return false; p = r.ptr; return true; };
        if (!num_f(x) || !num_f(y) || !num_f(z) || !num_i(n) || !num_i(who) || !num_i(serial)) return false;
        skip();
        tail = p < end ? *p : 0;
        return p == end;
    }
    // Is the mission with this number the one that runs where player `slot` is, in that player's game?
    bool runs_mission(int slot, int serial) const {
        const Mission& m = mission_in(clients[static_cast<size_t>(slot)].world);
        return m.state == MissionSt::Running && m.owner == slot && m.serial == serial;
    }
    // The host proposes a world variable (its game's time of day, its weather); whoever's game runs
    // the mission of a world, where that took it.
    void on_setvar(Client& c, int slot, Reader& r, uint64_t now) {
        SetVarMsg m;
        if (!decode(m, r) || !mine(c, m.token)) { stats.bad_packets++; return; }
        if (!within_rate(c, now)) return;
        c.last_recv_us = now;
        if ((slot != host && m.key != "ev.warp") || !current(c, m.token) || (c.transit && signal_key(m.key))) return; // it was the host a moment ago, or never was
        if (!may_set(m.key, m.value, slot)) { stats.vars_refused++; return; }
        // Five a second, and a client cannot fill the table: the last 32 places are the scripts' and the admin's.
        if (now - c.var_window_us > 1'000'000) { c.var_window_us = now; c.var_n = 0; }
        if (++c.var_n > 5) { stats.rate_limited++; return; }
        if (!signal_key(m.key) && !world.vars.count(m.key) && world.vars.size() >= 32) return;
        if (ask("var", {slot, m.key, m.value}) == -1) return;
        set_var(m.key, m.value, slot);
    }

    // At most 200 packets a second from one client.
    bool within_rate(Client& c, uint64_t now) {
        if (now - c.window_start_us > 1'000'000) { c.window_start_us = now; c.window_pkts = 0; }
        if (++c.window_pkts > 200) { stats.rate_limited++; return false; }
        return true;
    }

    // A client's new posture or car switches can change at most ten times a second.
    // Paint, breakage and health are descriptions; change them at most four times a second.
    static void take_details(Body& b, const Detail& d, VehicleLook look, Meta& meta, bool have, bool new_car, bool dead, uint64_t now) {
        if (dead && !meta.model2) { b.detail = {}; meta.look = {}; return; }
        if (dead) { b.detail = car_only(have ? d : b.detail); meta.look = have && look.known ? look : b.meta.look; return; }
        if (new_car) {
            b.detail.known = b.detail.on = b.detail.open = 0;
            b.detail.tilt_pitch = b.detail.tilt_roll = 0; b.detail.steer = 0;
        }
        if (have && d != b.detail && now - b.detail_us >= 100'000) { b.detail = d; b.detail_us = now; }
        if (!have || now - b.look_us < 250'000) look = new_car ? VehicleLook{} : b.meta.look;
        if (look.known && look != b.meta.look) b.look_us = now;
        meta.look = look;
    }

    static bool near(Vec3 a, Vec3 b, float m) { return (a - b).length2() < m * m; }
    // A player stops driving: the car's id is held a little longer, for the parked entry its
    // game is about to list (or for whoever gets in first).
    void leave_car(Client& c, uint64_t now) {
        if (c.car_sid == kNoLink) return;
        if (c.left_sid != kNoLink) free_sid(c.left_sid); // the one before was never listed
        c.left_sid = c.car_sid; c.left_model = c.car_model; c.left_body = c.b; c.left_world = c.place_world; c.left_until_us = now + 5'000'000;
        c.car_sid = kNoLink; c.car_model = 0;
    }
    // The car a passenger says it is in, if it can be: of a player at the wheel, or one that stands, or of some game's street or mission.
    uint16_t ride_in(const Client& c, int slot, uint16_t said, uint64_t model, Vec3 pos) const {
        if (!is_entity(said)) return kNoLink;
        const int32_t at = by_sid[said];
        if (at <= -2) {
            const int d = -(at + 2);
            const Client& driver = clients[static_cast<size_t>(d)];
            if (d == slot || !driver.active) return kNoLink;
            if (driver.left_sid == said) return driver.left_model == model && driver.left_world == c.world && near(driver.left_body.pos, pos, 30.0f) ? said : kNoLink;
            return driver.car_sid == said && driver.car_model == model && !driver.transit && driver.world == c.world && near(driver.b.pos, pos, 30.0f) ? said : kNoLink;
        }
        if (at < 0) return kNoLink;
        const Owned& e = owned[static_cast<size_t>(at)];
        return e.active && e.b.meta.kind == Kind::Vehicle && e.b.meta.model == model && world_at(static_cast<size_t>(at)) == c.world && near(e.b.pos, pos, 30.0f) ? said : kNoLink;
    }
    // The car a player on foot says it is getting into: anyone's, if it is close by. Its game
    // does not know the ids of its own street: those it says by their index.
    uint16_t boards(const Client& c, int slot, uint16_t said, Vec3 pos) const {
        const Body* b = nullptr;
        uint8_t w = 0;
        if (said < kMaxOwned) {
            const Owned& e = owned[static_cast<size_t>(slot) * kMaxOwned + said];
            if (!e.active) return kNoLink;
            said = e.sid;
        }
        if (!is_entity(said)) return kNoLink;
        const int32_t at = by_sid[said];
        if (at <= -2) {
            const Client& d = clients[static_cast<size_t>(-(at + 2))];
            if (!d.active || d.transit) return kNoLink;
            b = d.car_sid == said ? &d.b : &d.left_body; w = d.car_sid == said ? d.world : d.left_world;
        } else if (at >= 0) {
            const Owned& e = owned[static_cast<size_t>(at)];
            if (!e.active || e.b.meta.kind != Kind::Vehicle) return kNoLink;
            b = &e.b; w = world_at(static_cast<size_t>(at));
        } else return kNoLink;
        return w == c.world && near(b->pos, pos, 15.0f) ? said : kNoLink;
    }
    // One passenger to a seat. Two games can each think theirs got in first: whoever the
    // server heard in it keeps it, and the other is shown in the next free one (and moves to
    // the one it says once that is free).
    void take_seat(const Client& c, int slot, StateMsg& m) {
        // How many there are its own game says: ids of seats a car does not have would end up in
        // the last one it has, two riders in it. The ones too many are left standing.
        const int last = m.meta.room ? m.meta.room : 15;
        uint32_t used = 1; // seat 0 is the driver's
        for (int i = 0; i < cfg.max_players; ++i) {
            const Client& o = clients[static_cast<size_t>(i)];
            if (i != slot && o.active && o.b.has_state && (o.b.flags & kFlagVehicle) && o.b.meta.car == m.meta.car && o.b.meta.seat && !o.transit && o.world == c.world) used |= 1u << o.b.meta.seat;
        }
        auto free = [&](int s) { return s <= last && !(used & (1u << s)); };
        if (free(m.meta.seat)) return;
        stats.seats_contested++;
        if (c.b.meta.car == m.meta.car && c.b.meta.seat && free(c.b.meta.seat)) { m.meta.seat = c.b.meta.seat; return; }
        for (int s = 1; s <= last; ++s) if (free(s)) { m.meta.seat = static_cast<uint8_t>(s); return; }
        m.meta.car = kNoLink; // more riders than seats
    }
    // Which car a state is in, by the server's ids. On the way in `m.meta.car` is what the
    // client says (a car it saw, or nothing for a car of its own game); on the way out it is
    // the car's id as everyone knows it, or kNoLink. At the wheel of a car that stood parked
    // (its own, another player's, nobody's) the car changes hands and keeps its id.
    void resolve_car(Client& c, int slot, StateMsg& m, uint64_t now) {
        const bool in_car = (m.flags & kFlagVehicle) && m.meta.model2;
        const uint16_t said = m.meta.car;
        const uint64_t model = m.meta.model2;
        m.meta.car = kNoLink;
        c.full_car = kNoLink;
        if (!in_car) {
            leave_car(c, now);
            if (!(m.flags & (kFlagVehicle | kFlagDead)) && !c.dead) m.meta.car = boards(c, slot, said, m.pos);
            if (m.meta.car == kNoLink) m.meta.seat = 0;
            return;
        }
        if (m.meta.seat != 0) {
            leave_car(c, now);
            m.meta.car = ride_in(c, slot, said, model, m.pos);
            if (const uint16_t in = m.meta.car; in != kNoLink) { take_seat(c, slot, m); if (m.meta.car == kNoLink) c.full_car = in; }
            return;
        }
        const bool gone = is_entity(said) && by_sid[said] == -1; // names a car the server no longer has: as good as none
        if (c.car_sid != kNoLink && c.car_model == model && (said == kNoLink || said == c.car_sid || gone)) { m.meta.car = c.car_sid; return; } // carrying on
        leave_car(c, now); // from one car to another without a moment on foot
        if (is_entity(said) && !c.dead && !(m.flags & kFlagDead)) {
            const int32_t at = by_sid[said];
            if (at <= -2) { // a car its driver has just left and not listed yet (this player's own too)
                const int os = -(at + 2);
                Client& o = clients[static_cast<size_t>(os)];
                if (o.left_sid == said && o.left_model == model && (os == slot || (o.left_world == c.world && near(o.left_body.pos, m.pos, 30.0f) && may_take(said, slot, now)))) {
                    o.left_sid = kNoLink;
                    if (os != slot) { handed_to(said, slot, now); stats.car_handovers++; }
                    if (os != slot) { o.parked_taken = true; o.parked_taken_gen = kAnyGen; o.parked_taken_model = model; o.parked_taken_until_us = now + 3'000'000; }
                    c.car_sid = said;
                }
            } else if (at >= 0 && k_at(static_cast<size_t>(at)) < kParkedK && owner_at(static_cast<size_t>(at)) >= 0) {
                // A street car of some game (or its mission's), shown here: this player took it (pulled its driver out,
                // or got into one that stood). It goes on as this player's car, under its id.
                const size_t ix = static_cast<size_t>(at);
                const Owned& e = owned[ix];
                if (e.active && e.b.meta.kind == Kind::Vehicle && e.b.meta.model == model && !(e.b.detail.on & kCarWrecked) &&
                    world_at(ix) == c.world && near(e.b.pos, m.pos, 10.0f) && may_take(said, slot, now))
                    take_street_car(slot, ix, now);
            } else if (at >= 0 && k_at(static_cast<size_t>(at)) == kParkedK) {
                Owned& e = owned[static_cast<size_t>(at)];
                const int os = owner_at(static_cast<size_t>(at));
                if (e.active && e.b.meta.kind == Kind::Vehicle && e.b.meta.model == model && (os == slot || (world_at(static_cast<size_t>(at)) == c.world && near(e.b.pos, m.pos, 30.0f) && may_take(said, slot, now)))) {
                    if (os >= 0 && os != slot) { Client& o = clients[static_cast<size_t>(os)]; o.parked_taken = true; o.parked_taken_gen = e.cgen; }
                    if (os != slot) { handed_to(said, slot, now); stats.car_handovers++; }
                    if (os == slot) c.k_not_before[kParkedK] = now;
                    remove_at(static_cast<size_t>(at), now, true); // nobody is told it is gone: it goes on as this player's car
                    c.car_sid = said;
                }
            }
        }
        if (c.car_sid == kNoLink && said == kNoLink && !c.dead && !(m.flags & kFlagDead)) {
            // A car of its own game: if it is one of its own street (it is the authority, and the
            // others see that car), it keeps its id, so the others see the player get into it.
            size_t best = owned.size();
            float best_d2 = 6.0f * 6.0f;
            for (int k = 0; k < kMissionK0; ++k) {
                const size_t ix = static_cast<size_t>(slot) * kMaxOwned + static_cast<size_t>(k);
                const Owned& e = owned[ix];
                if (!e.active || e.b.meta.kind != Kind::Vehicle || e.b.meta.model != model || (e.b.detail.on & kCarWrecked)) continue;
                const float d2 = (e.b.pos - m.pos).length2();
                if (d2 < best_d2) { best_d2 = d2; best = ix; }
            }
            if (best < owned.size()) take_street_car(slot, best, now);
        }
        if (c.car_sid == kNoLink) {
            // An explicit claim is for that car only. A refused claim can be repeated, without
            // making another car on every packet. Only a new car of its own game needs an id.
            if ((said != kNoLink && !gone) || c.dead || (m.flags & kFlagDead)) return;
            if (said == kNoLink) c.car_sid = back_to(c, model, m.pos, now);
            if (c.car_sid == kNoLink) c.car_sid = alloc_sid();
        }
        if (c.car_sid == kNoLink) return;
        by_sid[c.car_sid] = held_by(slot);
        c.car_model = model;
        m.meta.car = c.car_sid;
    }

    // Player `slot` drives off in the street car at `ix`: its id is now that player's car, its
    // entry is let go without a word to the viewers (the same car goes on, held by the player),
    // and the game that listed it is told to let its own copy go and is not heard of it again.
    void take_street_car(int slot, size_t ix, uint64_t now) {
        Owned& e = owned[ix];
        const int os = owner_at(ix), k = k_at(ix);
        const uint16_t sid = e.sid;
        const uint8_t gen = e.cgen;
        Client& o = clients[static_cast<size_t>(os)];
        o.taken[k] = {true, gen, now};
        o.k_not_before[k] = now; // its game's word on that index from before this moment is old news, whatever generation it names
        handed_to(sid, slot, now);
        remove_at(ix, now, true);
        clients[static_cast<size_t>(slot)].car_sid = sid;
        stats.car_handovers++;
        if (os != slot) queue_rel(o, RelKind::Given, static_cast<uint16_t>(k), "", sid, gen, {}, 0, 0, static_cast<uint16_t>(slot));
    }

    void on_state(Client& c, int slot, Reader& r, uint64_t now) {
        StateMsg m;
        if (!decode(m, r) || !mine(c, m.token)) { stats.bad_packets++; return; }
        // States have a budget of their own: a burst of anything else (a blast in a crowd, told ped by ped) never freezes the player.
        if (now - c.state_window_us > 1'000'000) { c.state_window_us = now; c.state_pkts = 0; }
        if (++c.state_pkts > 250) { stats.rate_limited++; return; }
        c.last_recv_us = now;
        if (c.b.has_state && static_cast<int32_t>(m.seq - c.last_seq) <= 0) return; // old or duplicated
        // Acks free the reliable queue.
        for (int lane = 0; lane < kLanes; ++lane)
            if (static_cast<int16_t>(m.rel_ack[lane] - last_sent(c, lane)) > 0) { stats.violations++; return; } // an ack of what was never sent
        for (int lane = 0; lane < kLanes; ++lane) {
            RelQueue& q = c.rel[lane];
            if (!q.empty() && static_cast<int16_t>(m.rel_ack[lane] - q.front().id) >= 0) c.rel_wait_us[lane] = now; // it acks: it is not stuck
            while (!q.empty() && static_cast<int16_t>(m.rel_ack[lane] - q.front().id) >= 0) q.pop_front();
            if (static_cast<int16_t>(m.rel_ack[lane] - c.rel_ack[lane]) > 0) c.rel_ack[lane] = m.rel_ack[lane];
        }
        c.echo_client_time = m.client_time;
        c.echo_recv_us = now;
        c.last_seq = m.seq;
        if (c.dead && !c.knows_us && m.heard == ((c.life & 127) | 128)) c.knows_us = now;
        // Of the world it was in before the server moved it: its acks and its clock count, where it stood does not.
        if (wire_token(c.token, c.epoch) != m.token) { stats.stale_epoch++; return; }
        const bool arrival = c.transit;
        if (arrival && (m.flags & kFlagAway)) return; // still loading: it is not there yet
        // A state is at most 250 ms old and never from the future.
        uint64_t sample = std::clamp<uint64_t>(m.sample_time, now > 250'000 ? now - 250'000 : 0, now);
        c.delay_us = c.delay_us ? (c.delay_us * 7 + (now - sample)) / 8 : now - sample;
        bool ok = m.pos.finite() && m.vel.finite() && std::fabs(m.pos.x) <= kWorldXY && std::fabs(m.pos.y) <= kWorldXY &&
                  std::fabs(m.pos.z) <= kWorldZ && m.vel.length() <= cfg.max_speed * 1.5f;
        bool jump = false;
        if (ok && arrival) { c.move_budget = 5.0f; jump = true; } // wherever in the new world it was put
        else if (ok && c.b.has_state && !(m.flags & kFlagAway)) { // (a game that is not running is kept where it was, below)
            // A distance budget: it fills at the speed limit and holds half a second of it,
            // so late or bunched packets pass and a sustained speed above the limit does not.
            // Time that did not advance (the same stamp again) adds nothing.
            const float limit = cfg.max_speed * 1.5f;
            float dt = sample > c.b.sample_us ? static_cast<float>(sample - c.b.sample_us) * 1e-6f : 0.0f;
            float budget = std::min(c.move_budget + limit * dt, limit * 0.5f + 5.0f);
            float moved = (m.pos - c.b.pos).length();
            if (moved <= budget) c.move_budget = budget - moved;
            // Further than that is a jump (fast travel, a loaded save, a game back from a loading
            // screen): once every 2 s, whether the client flagged it or not; its flag can be lost
            // and a cheat would set it anyway. Being away for a moment buys no extra jump.
            else if (now - c.last_teleport_us > 2'000'000) { c.last_teleport_us = now; c.move_budget = 5.0f; jump = true; }
            else ok = false;
        }
        if (!ok) { stats.violations++; return; }
        Body& b = c.b;
        const bool car = (m.flags & kFlagVehicle) && m.meta.model2;
        const bool its_car = car && m.meta.seat == 0;
        if ((m.has_detail && !its_car && (car_part(m.detail) || m.meta.look.known)) || (m.has_detail && (m.meta.look.known & kLookHealth) && m.meta.look.health > 1000) ||
            (m.flags & ~kFlagsFromClient) || m.meta.seat > 15 || (m.has_detail && (m.detail.ped2 & kPedAway))) {
            stats.violations++; return;
        }
        // Its game stopped running, or runs again. While it does not, the others are shown so.
        const bool away = (m.flags & kFlagAway) != 0;
        if (away != c.away) {
            c.away = away; c.away_since_us = now;
            // The shield is for a loading screen now and then, not for one after another.
            if (away) { c.shield_us = !c.back_us || now - c.back_us > 60'000'000 ? now : 0; }
            else { // back: what was kept for it is its own to list again, from now
                c.back_us = now;
                for (int k = kMissionK0; k < kMaxOwned; ++k)
                    if (Owned& e = owned[static_cast<size_t>(slot) * kMaxOwned + k]; e.active) e.seen_us = now;
            }
        }
        if (away) m.vel = {}; // a game that is not running moves nowhere
        if (away && b.has_state) {
            // ...and changes nothing: what a paused game says of its cars is of the moment it
            // stopped, and the world has gone on. Its place, its car, its seat stay as they were
            // last heard, and nobody's car changes hands for it, until it runs again.
            m.pos = b.pos; m.heading = b.heading; m.meta = b.meta;
            m.flags = static_cast<uint8_t>((m.flags & kFlagDead) | (b.flags & kFlagVehicle));
            if (is_entity(m.meta.car) && by_sid[m.meta.car] == -1) m.meta.car = kNoLink; // the car has gone meanwhile
            if (!(b.flags & kFlagVehicle)) { m.meta.car = kNoLink; m.meta.seat = 0; } // it gets into nothing just now
        } else {
            resolve_car(c, slot, m, now);
            const bool new_car = b.meta.model2 != m.meta.model2 || b.meta.car != m.meta.car || b.meta.seat != m.meta.seat ||
                                 ((b.flags ^ m.flags) & kFlagVehicle);
            take_details(b, m.detail, m.meta.look, m.meta, m.has_detail, new_car, c.dead || (m.flags & kFlagDead), now);
        }
        m.meta.room = 0; // (the server's to know, not the others')
        if (away) b.detail.ped2 |= kPedAway;
        else b.detail.ped2 &= static_cast<uint8_t>(~kPedAway);
        const Vec3 was_at = b.pos;
        const uint64_t was_us = b.sample_us;
        const bool first = !b.has_state;
        b.pos = m.pos; b.vel = m.vel; b.heading = m.heading;
        c.client_dead = (m.flags & kFlagDead) != 0;
        c.died |= c.client_dead;
        b.flags = static_cast<uint8_t>((m.flags & kFlagsOfEntity) | (jump ? kFlagTeleport : 0) | (c.dead ? kFlagDead : 0)); // a jump: viewers snap, they do not glide
        b.sample_us = std::max(sample, b.sample_us);
        b.has_state = true;
        if (!(m.meta == b.meta)) { b.meta = m.meta; b.meta_ver++; }
        if (c.hist_n && c.hist[(c.hist_n - 1) % kHistory].t_us == b.sample_us) {
            Past& last = c.hist[(c.hist_n - 1) % kHistory];
            last = {b.sample_us, b.pos, b.vel, jump || last.jump, pose_of(b)};
        } else c.hist[c.hist_n++ % kHistory] = {b.sample_us, b.pos, b.vel, jump, pose_of(b)};
        if (arrival) { c.transit = false; c.place_world = c.world; later("arrive", {slot, static_cast<int>(c.world)}); }
        if (host < 0) elect_host(now);
        // (Further than anything moves between two samples, said to be a jump or not: it was not on the way.)
        watch_step(slot, was_at, first || jump || (m.flags & kFlagTeleport) || (b.pos - was_at).length() > 5.0f + cfg.max_speed * 1.5f * static_cast<float>(b.sample_us - std::min(b.sample_us, was_us)) * 1e-6f);
        if (c.client_dead && !c.dead) set_dead(slot, -1, now); // died in its own game (a fall, the street)
    }

    // What this client's game has on its street. Only the authority of a street is heard:
    // two games populating the same place would show everything twice. The one exception
    // is index kParkedK, the car a player left: every player's is heard, wherever it stands.
    void on_entities(Client& c, int slot, Reader& r, uint64_t now) {
        EntitiesMsg m;
        if (!decode(m, r) || !mine(c, m.token)) { stats.bad_packets++; return; }
        if (!within_rate(c, now)) return;
        c.last_recv_us = now;
        if (!cfg.entities || !current(c, m.token) || !c.b.has_state) return;
        stats.entity_msgs++;
        uint64_t sample = std::clamp<uint64_t>(m.sample_time, now > 250'000 ? now - 250'000 : 0, now);
        for (int i = 0; i < m.count; ++i) {
            const OwnedEntity& in = m.e[i];
            const bool parked = in.k == kParkedK, actor = in.k >= kMissionK0 && !parked;
            if (actor ? !cfg.mission_entities : !parked && (!c.authority || in.k >= cfg.max_street)) continue;
            bool ok = in.pos.finite() && in.vel.finite() && std::fabs(in.pos.x) <= kWorldXY && std::fabs(in.pos.y) <= kWorldXY &&
                      std::fabs(in.pos.z) <= kWorldZ && in.vel.length() <= cfg.max_speed * 1.5f && in.model != 0 &&
                      (parked ? in.kind == Kind::Vehicle // one car, wherever it was left
                              : (in.pos - c.b.pos).length2() <= cfg.entity_reach * cfg.entity_reach); // a client cannot put things across the map
            if (in.has_detail && (in.kind == Kind::Ped ? (car_part(in.detail) || (in.look.known & ~kLookHealth)) : (ped_part(in.detail) || ((in.look.known & kLookHealth) && in.look.health > 1000)))) ok = false;
            if (!ok) { stats.violations++; continue; }
            size_t idx = static_cast<size_t>(slot) * kMaxOwned + in.k;
            Owned& e = owned[idx];
            bool fresh = !e.active || e.cgen != in.gen || e.b.meta.model != in.model || e.b.meta.kind != in.kind;
            if (parked && c.parked_taken) { // someone drove off in that one
                if (c.parked_taken_gen == kAnyGen) {
                    if (now < c.parked_taken_until_us && in.model == c.parked_taken_model) c.parked_taken_gen = in.gen; // the one it had not listed yet
                    else c.parked_taken = false;
                }
                if (c.parked_taken) { if (in.gen == c.parked_taken_gen) continue; c.parked_taken = false; }
            }
            if (m.sample_time < c.k_not_before[in.k]) { stats.stale_owner++; continue; } // from before that index changed hands
            if (!parked) { // a street or mission car another player drove off in: its old entry is not heard
                Client::Taken& t = c.taken[in.k];
                if (t.on && t.gen == in.gen) { t.seen_us = now; continue; }
                t.on = false; // the index is something else now
            }
            if (e.active && sample <= e.b.sample_us) continue; // late or duplicate part of a list
            if (fresh && e.active && now - e.born_us < 250'000) continue; // an index is not made anew more than four times a second
            if (fresh) {
                // The car a player has just stepped out of keeps the id it had while driven.
                const bool same_car = parked && c.left_sid != kNoLink && c.left_model == in.model;
                const uint16_t back = parked && !same_car ? back_to(c, in.model, in.pos, now) : kNoLink;
                const uint16_t sid = same_car ? c.left_sid : back != kNoLink ? back : alloc_sid();
                if (sid == kNoLink) continue;
                if (same_car) c.left_sid = kNoLink;
                if (e.active) remove_at(idx, now);
                entity_count++; c.owned_n++; stats.peak_entities = std::max(stats.peak_entities, entity_count);
                e = Owned{};
                e.active = true;
                e.born_us = now;
                e.cgen = in.gen;
                e.sid = sid;
                by_sid[sid] = static_cast<int32_t>(idx);
                e.b.gen = sid_gen[sid] & 7;
                e.b.meta.kind = in.kind;
                e.b.meta.model = in.model;
                e.b.meta.owner = static_cast<uint16_t>(slot);
                e.b.meta.k = in.k;
                e.b.meta_ver = ++meta_clock;
            }
            Body& b = e.b;
            bool jump = !fresh && (in.pos - b.pos).length2() > 30.0f * 30.0f;
            b.pos = in.pos; b.vel = in.vel; b.heading = in.heading;
            b.flags = static_cast<uint8_t>((in.flags & (in.kind == Kind::Ped ? kFlagsOfOwned : static_cast<uint8_t>(kFlagTeleport))) | (jump ? kFlagTeleport : 0) | (in.kind == Kind::Vehicle ? kFlagVehicle : 0));
            b.sample_us = std::max(sample, b.sample_us);
            b.has_state = true;
            Meta meta = b.meta;
            meta.model2 = in.model2;
            if (in.kind == Kind::Ped) {
                // A ped's health is kept here: its owner's game may only say it is lower (its
                // own street did it); what the other games do comes through on_harm.
                if (in.has_detail && (in.look.known & kLookHealth) && (e.hp < 0 || in.look.health < e.hp)) e.hp = in.look.health;
                if (in.flags & kFlagDead) e.hp = e.hp < 0 ? -1 : 0;
                if (e.hp == 0) b.flags |= kFlagDead; // dead here is dead, whatever its owner's game still shows
                Detail d = in.detail;
                VehicleLook none;
                take_details(b, d, none, meta, in.has_detail, fresh, (b.flags & kFlagDead) != 0, now);
                meta.look = {};
                if (e.hp >= 0) { meta.look.known = kLookHealth; meta.look.health = static_cast<uint16_t>(e.hp); }
            } else take_details(b, in.detail, in.look, meta, in.has_detail, fresh, false, now);
            if (b.meta != meta) { b.meta = meta; b.meta_ver = ++meta_clock; }
            e.seen_us = now;
        }
    }

    // A packet of this session, newer than any before it, came from another address (a NAT
    // rebinding, another network). The session does not move there yet: a packet can be
    // captured and sent on from anywhere. The new address is asked a question only the
    // client can read, at most ten times a second; the answer from that address moves it.
    void path_check(Client& c, const Addr& from, uint64_t now) {
        auto other = by_addr.find(from);
        if (other != by_addr.end()) return; // that address is another live session's
        if (c.path_check && now - c.path_sent_us < 100'000) return;
        if (!c.path_check || !(c.path_addr == from)) {
            c.path_check = 0;
            if (!random_bytes(&c.path_check, sizeof c.path_check)) { c.path_check = 0; return; } // a guessable question proves nothing
            c.path_addr = from; c.path_check |= 1;
        }
        c.path_sent_us = now;
        uint8_t b[32];
        send_sealed_to(c, b, encode_path_check(c.token, c.path_check, b, sizeof b), from);
    }
    void migrate(Client& c, int slot, const Addr& from) {
        auto other = by_addr.find(from);
        if (other != by_addr.end() && other->second != slot) return;
        by_addr.erase(c.addr);
        c.addr = from;
        by_addr[from] = slot;
        c.path_check = 0;
        stats.migrations++;
    }

    // So many packets a second, and no more, are opened (a key exchange, a cipher) for anyone: a
    // session from its own address may send kSessionRaw; an address that is no session's
    // kStrangerRaw. What is over is dropped for the price of a look, so a flood from one
    // place takes neither the tick's time nor the others' turn.
    static constexpr uint32_t kSessionRaw = 800, kStrangerRaw = 200, kStrangersRaw = 4000;
    std::unordered_map<uint64_t, uint32_t> strangers;
    uint64_t strangers_us = 0;
    uint32_t strangers_n = 0;
    bool stranger_ok(const Addr& from, uint64_t now) {
        if (now - strangers_us > 1'000'000) { strangers_us = now; strangers.clear(); strangers_n = 0; }
        const uint64_t key = limited(from) ? ip_key(from) : mix64(ip_key(from) ^ from.port);
        const auto it = strangers.find(key);
        if (it == strangers.end() ? strangers.size() >= 4096 : it->second >= kStrangerRaw) { stats.flood_drops++; return false; }
        if (strangers_n >= kStrangersRaw) { stats.flood_drops++; return false; }
        ++strangers_n;
        if (it == strangers.end()) strangers[key] = 1; else ++it->second;
        return true;
    }

    void on_packet(const Addr& from, const uint8_t* b, size_t n, uint64_t now) {
        stats.pkts_in++;
        if (n > kMaxDatagram) { stats.bad_packets++; return; }
        // Another version of this protocol: say which one we speak. Only to a full-size
        // packet, so the 4-byte answer cannot be used to flood anyone.
        if (other_version(b, n)) {
            stats.wrong_version++;
            if (!stranger_ok(from, now)) return;
            if (n >= kHelloSize) { uint8_t v[4]; send(v, encode_version_reply(v), from); }
            return;
        }
        Reader clear(b, n);
        Msg type;
        if (!parse_header(clear, type)) { stats.bad_packets++; return; }
        if (type == Msg::Hello) {
            if (n < kHelloSize) { stats.bad_packets++; return; }
            if (!stranger_ok(from, now)) return;
            if (refused(from, now)) { stats.refused_banned++; return; }
            ChallengeMsg ch;
            ch.nonce = clear.u64();
            ch.cookie = cookie(from, ch.nonce, bucket(now));
            std::memcpy(ch.server_pub, pk, 32);
            send(buf, encode(ch, buf, sizeof buf), from);
            return;
        }
        if (type == Msg::Connect) { if (stranger_ok(from, now)) on_connect(from, b, n, now); return; }
        // Everything else is sealed with the session key of the slot it names.
        int slot = clear.u16();
        if (!clear.ok() || slot >= cfg.max_players || !clients[static_cast<size_t>(slot)].active) return;
        Client& c = clients[static_cast<size_t>(slot)];
        if (from == c.addr) {
            if (now - c.raw_window_us > 1'000'000) { c.raw_window_us = now; c.raw_n = 0; }
            if (++c.raw_n > kSessionRaw) { stats.flood_drops++; return; }
        } else if (!stranger_ok(from, now)) return;
        uint8_t plain[kMaxDatagram];
        const uint64_t newest_before = c.sess.recv_max;
        size_t k = open(c.sess, false, b, n, kClientPrefix, plain, sizeof plain);
        if (!k) { stats.bad_packets++; return; }
        const bool elsewhere = !(from == c.addr), newest = c.sess.recv_max > newest_before;
        Reader r(plain, k);
        if (!parse_header(r, type)) { stats.bad_packets++; return; }
        r.u16();
        switch (type) {
        case Msg::State: on_state(c, slot, r, now); break;
        case Msg::SetVar: on_setvar(c, slot, r, now); break;
        case Msg::Projectile: on_projectile(c, slot, r, now); break;
        case Msg::Chat: on_chat(c, slot, r, now); break;
        case Msg::Fire: on_fire(c, slot, r, now); break;
        case Msg::Entities: on_entities(c, slot, r, now); break;
        case Msg::Harm: on_harm(c, slot, r, now); break;
        case Msg::Mission: on_mission(c, slot, r, now); break;
        case Msg::Use: on_use(c, slot, r, now); break;
        case Msg::Ready: on_ready(c, slot, r, now); break;
        case Msg::Saw: on_saw(c, slot, r, now); break;
        case Msg::Disconnect: if (r.u32() == c.token && r.ok()) drop(slot, false); return;
        case Msg::PathReply: {
            uint32_t token = r.u32(); uint64_t check = r.u64();
            if (r.ok() && token == c.token && elsewhere && c.path_check && check == c.path_check && from == c.path_addr) migrate(c, slot, from);
            return;
        }
        default: stats.bad_packets++; break;
        }
        if (elsewhere && newest) path_check(c, from, now);
    }

    // Reads what has come in, until there is no more or `until` is past: however much arrives,
    // the tick comes round (what is left over waits in the system's buffer, or is lost there).
    void drain(uint64_t until) {
        for (;;) {
            int n = sock.recv_batch();
            if (n <= 0) break;
            uint64_t now = now_us();
            for (int i = 0; i < n; ++i) on_packet(sock.from(i), sock.data(i), sock.size(i), now);
            if (n < UdpSocket::kBatch) break;
            if (now_us() >= until) { stats.recv_cut++; break; }
        }
        sock.flush(); // the answers
    }

    static uint64_t cell_key(int cx, int cy) { return (static_cast<uint64_t>(static_cast<uint32_t>(cx)) << 32) | static_cast<uint32_t>(cy); }
    uint64_t cell_of(Vec3 p) const { return cell_key(static_cast<int>(std::floor(p.x / cfg.cell_size)), static_cast<int>(std::floor(p.y / cfg.cell_size))); }

    // How often `target` should reach `viewer`, in updates per second.
    float player_rate(const Body& viewer, const Body& target, float dist) const {
        if (dist < 60.0f) return static_cast<float>(cfg.tick_rate);
        Vec3 to = viewer.pos - target.pos;
        Vec3 rel = target.vel - viewer.vel;
        float closing = dist > 1.0f ? (rel.x * to.x + rel.y * to.y + rel.z * to.z) / dist : 0.0f;
        if (closing > 15.0f && dist < 300.0f) return static_cast<float>(cfg.tick_rate); // coming at you fast
        if (dist < 200.0f) return 30.0f;
        return 10.0f;
    }

    // 0: the viewer's own prediction of this target is still right, say nothing.
    // 1: a repeat or a keep-alive. 2: something changed.
    // `delay_us`: how long a packet takes to reach this viewer.
    uint8_t needs_send(const View& s, const Body& t, uint64_t now, float dist, uint64_t delay_us) const {
        if (!s.valid || s.gen != t.gen || s.meta_ver != t.meta_ver) return 2;
        if (t.detail != s.detail) return 2;
        if (s.confirm || s.detail_repeat || s.meta_repeat) return 1;
        if (t.flags != s.s.flags) return 2;
        uint64_t quiet = now - std::min(now, s.sent_us);
        if (quiet > 500'000) return 1; // even a statue is confirmed twice a second
        if (t.sample_us <= s.s.t_us) return 0;
        // Moving: stay inside the viewer's extrapolation limit: 250 ms plus its round trip
        // (twice its delay, 350 ms at most) from the sample. The state is already `age` old
        // and takes `delay` more to arrive; 50 ms are kept in hand. At most every 150 ms.
        if (t.vel.length2() > 0.01f) {
            int64_t spare = 250'000 + std::min<int64_t>(2 * static_cast<int64_t>(delay_us), 350'000) - 50'000 - static_cast<int64_t>(delay_us) -
                            static_cast<int64_t>(now - std::min(now, t.sample_us));
            if (static_cast<int64_t>(quiet) > std::clamp<int64_t>(spare, 0, 150'000)) return 1;
        }
        if ((t.vel - s.s.vel).length2() > 0.09f) return 2;
        float allowed = cfg.send_error_m + dist * 0.0005f;
        if ((predict(s.s, t.sample_us, Model::Auto, 0.25f) - t.pos).length2() > allowed * allowed) return 2;
        if (std::fabs(wrap_angle(t.heading - predict_heading(s.s, t.sample_us, Model::Auto, 0.25f))) > 0.03f) return 2;
        return 0;
    }

    size_t tick_budget() const { return static_cast<size_t>(cfg.max_client_kbps) * 125 / static_cast<size_t>(cfg.tick_rate); }

    void replicate(int vi, uint64_t now) {
        Client& v = clients[static_cast<size_t>(vi)];
        auto& ev = eviews[static_cast<size_t>(vi)];
        View* const players = views.data() + static_cast<size_t>(vi) * cfg.max_players;
        eligible.clear();
        if (v.b.has_state && !v.transit) { // (on its way to another world it is not told what is there: it is nowhere yet)
            const float r = cfg.interest_radius;
            // Interest is a little wider than the radius: what is shown stays shown out to
            // `keep` (so a thing on the edge does not flicker in and out), and what is coming
            // closer fast is shown early, by how far it closes in interest_lookahead_s (at most
            // to `outer`), so it is there, already moving, when it crosses the radius.
            const float keep = r * 1.2f, outer = r * 1.25f;
            const float tick_rate = static_cast<float>(cfg.tick_rate);
            int reach = static_cast<int>(std::ceil(outer / cfg.cell_size));
            int cx = static_cast<int>(std::floor(v.b.pos.x / cfg.cell_size)), cy = static_cast<int>(std::floor(v.b.pos.y / cfg.cell_size));
            // Street life is sent at most 20 times a second, so each entity is only looked at on
            // every third tick at 60 Hz (which third depends on its id, to spread the work).
            const uint64_t ent_period = static_cast<uint64_t>(std::max(1, cfg.tick_rate / 20));
            auto consider = [&](const Spot& spot) {
                const uint16_t id = spot.id;
                if (spot.world != v.world) return;
                float d2 = (spot.pos - v.b.pos).length2();
                if (d2 > outer * outer) return;
                const bool ent = is_entity(id);
                int owner = -1;
                if (ent) {
                    if (by_sid[id] < 0) return; // gone since the grid was drawn (a script took it away this tick)
                    owner = owner_at(static_cast<size_t>(by_sid[id]));
                    if (owner == vi || (stats.ticks + id) % ent_period != 0) return;
                } else if (id == vi) return;
                const Body& t = body(id);
                if (d2 > r * r) { // beyond the radius: shown already and within `keep`, or closing in
                    const View* was = ent ? ev.find(id) : &players[id];
                    const bool shown = was && was->valid && was->gen == t.gen && now - std::min(now, was->seen_us) < 1'000'000;
                    if (!(shown && d2 <= keep * keep)) {
                        const Vec3 rel = spot.pos - v.b.pos, rv = t.vel - v.b.vel;
                        const float closing = -(rel.x * rv.x + rel.y * rv.y + rel.z * rv.z) / std::sqrt(d2); // m/s towards the viewer
                        const float ahead = std::min(closing * cfg.interest_lookahead_s, outer - r);
                        if (closing <= 0 || d2 > (r + ahead) * (r + ahead)) return;
                        stats.interest_early++;
                    }
                }
                if (!ent || owner >= 0) { // (a car nobody owns needs no introduction)
                    View& intro = players[ent ? owner : id];
                    if (intro.wait_intro) {
                        if (!introduced(v, intro.intro)) return; // not introduced yet
                        intro.wait_intro = false;
                    }
                }
                View& vw = ent ? ev[id] : players[id];
                vw.seen_us = now;
                // Street life mostly waits between sends. Its rate needs only squared distance.
                const float dist = ent ? 0.0f : std::sqrt(d2);
                const float rate = ent ? (d2 < 60.0f * 60.0f ? 20.0f : d2 < 200.0f * 200.0f ? 10.0f : 5.0f) : player_rate(v.b, t, dist);
                vw.acc += ent ? rate * static_cast<float>(ent_period) / tick_rate : rate / tick_rate;
                if (vw.acc < 1.0f) return;
                uint8_t why = cfg.send_on_change ? needs_send(vw, t, now, ent ? std::sqrt(d2) : dist, v.delay_us) : 2;
                if (!why) { vw.acc = 1.0f; stats.suppressed++; return; } // stays due: a change goes out on the tick it happens
                eligible.push_back({vw.acc, id, why});
            };
            if (reach > 8) { // a radius of many cells (small private servers): walking everything is cheaper than the cells
                for (int ti = 0; ti < cfg.max_players; ++ti) {
                    const Client& t = clients[static_cast<size_t>(ti)];
                    if (!t.active) continue;
                    if (t.b.has_state && !t.transit) consider({t.b.pos, static_cast<uint16_t>(ti), t.world});
                    if (t.owned_n > 0)
                        for (int k = 0; k < kMaxOwned; ++k)
                            if (const Owned& e = owned[static_cast<size_t>(ti) * kMaxOwned + k]; e.active) consider({e.b.pos, e.sid, t.world});
                }
                for (size_t i = orphan0(); i < owned.size(); ++i) if (owned[i].active) consider({owned[i].b.pos, owned[i].sid, owned[i].world});
            } else {
                for (int dx = -reach; dx <= reach; ++dx) for (int dy = -reach; dy <= reach; ++dy) {
                    auto it = grid.find(cell_key(cx + dx, cy + dy));
                    if (it == grid.end()) continue;
                    for (const Spot& spot : it->second.spots) consider(spot);
                }
            }
        }
        // One budget for everything sent to a client in a tick: what the reliable lane took
        // just now is not there for the snapshot (the header always goes: it carries health).
        const size_t budget = tick_budget(), left = budget > v.tick_bytes + kSealOverhead ? budget - v.tick_bytes - kSealOverhead : 0;
        size_t cap = std::clamp<size_t>(left, kSnapshotHeaderSize, kMaxDatagram - kSealOverhead);
        size_t max_rec = (cap - kSnapshotHeaderSize) / kRecordSize;
        // The most pressing first, each by the room it really takes (a description is as long as
        // the movement): one that does not fit stays due, and the next that does goes in its place.
        auto more = [](const Cand& a, const Cand& b) { return a.prio > b.prio; };
        if (eligible.size() > 2 * max_rec) {
            std::nth_element(eligible.begin(), eligible.begin() + static_cast<long>(2 * max_rec), eligible.end(), more);
            eligible.resize(2 * max_rec);
        }
        if (eligible.size() * (kRecordSize + kMetaSize + kMaxLookSize + kMaxDetailSize) > cap - kSnapshotHeaderSize) std::sort(eligible.begin(), eligible.end(), more);
        Writer w(buf, cap);
        SnapshotHeader h;
        h.seq = v.snap_seq + 1;
        h.server_time = now;
        h.echo_client_time = v.echo_client_time;
        h.hold_us = v.echo_client_time ? static_cast<uint32_t>(std::min<uint64_t>(now - std::min(now, v.echo_recv_us), 0xFFFFFFFFu)) : 0;
        h.ack_seq = v.last_seq; h.life = v.life; h.hurt = v.hurt; h.world = v.world; h.epoch = v.epoch;
        if ((v.b.flags & kFlagVehicle) && v.b.meta.seat && is_entity(v.b.meta.car)) { h.ride = v.b.meta.car; h.seat = v.b.meta.seat; }
        else h.ride = v.full_car; // (seat 0: it asked for a seat in that one and there is none)
        if (const Owned& stood = owned[static_cast<size_t>(vi) * kMaxOwned + kParkedK]; v.car_sid != kNoLink) h.car = v.car_sid;
        else h.car = stood.active ? stood.sid : v.left_sid;
        h.health = static_cast<uint8_t>(v.dead ? 0 : std::clamp(v.health, 1, 100));
        h.you = static_cast<uint8_t>((v.authority ? kYouAuthority : 0) | (vi == host ? kYouHost : 0) | (v.covered ? kYouCovered : 0));
        encode(h, w);
        int count = 0;
        // A player who went to another world: gone for those it left, said twice.
        for (const WorldTomb& t : world_tombs) {
            if (t.world != v.world || t.id == vi || w.left() < kRecordSize || count >= 255) continue;
            if (const Client& o = clients[t.id]; o.active && o.b.gen == t.gen && o.world == v.world && !o.transit) continue; // it is back already
            View& pv = players[t.id];
            if (!pv.valid || pv.gen != t.gen) continue;
            EntityRecord e;
            e.id = t.id; e.gen = t.gen; e.flags = kFlagGone; e.pos = pv.s.pos; e.heading = pv.s.heading;
            encode(e, w);
            count++;
            if (++pv.gone >= 2) { pv.valid = false; pv.gone = 0; }
        }
        // What this viewer was shown and is no more: said twice, then forgotten.
        if (!ev.empty())
            for (const Tomb& t : tombs) {
                if (w.left() < kRecordSize || count >= 255) break; // the rest are still due next tick
                View* it = ev.find(t.id);
                if (!it || !it->valid || it->gen != t.gen) continue;
                EntityRecord e;
                e.id = t.id; e.gen = t.gen; e.flags = kFlagGone; e.pos = it->s.pos; e.heading = it->s.heading;
                encode(e, w);
                count++;
                if (++it->gone >= 2) ev.erase(t.id);
            }
        for (const Cand& cand : eligible) {
            const Body& t = body(cand.id);
            View& st = view(vi, cand.id);
            EntityRecord e;
            const bool same = st.valid && st.gen == t.gen;
            const bool new_meta = !same || st.meta_ver != t.meta_ver;
            const bool new_detail = t.detail != (same ? st.detail : Detail{});
            const bool used_detail = (same && st.detail_used) || new_detail;
            e.has_meta = new_meta || st.meta_repeat || now - st.meta_us > 2'000'000;
            e.has_detail = used_detail && (new_detail || st.detail_repeat || e.has_meta);
            const size_t meta_bytes = e.has_meta ? kMetaSize + (t.meta.look.known ? look_size(t.meta.look) : 0) : 0;
            if (w.left() < kRecordSize + meta_bytes + (e.has_detail ? detail_size(t.detail) : 0) || count >= 255) continue; // stays due, with its priority
            e.id = cand.id; e.pos = t.pos; e.vel = t.vel; e.heading = t.heading; e.flags = t.flags; e.gen = t.gen; e.meta = t.meta; e.detail = t.detail;
            uint64_t age_us = now - std::min(now, t.sample_us);
            e.age_ms = static_cast<uint8_t>(std::min<uint64_t>(age_us / 1000, 255));
            if (age_us > 250'000) e.vel = {}; // its sender has stalled (a loading screen): do not extrapolate an old state
            encode(e, w);
            count++;
            if (is_entity(cand.id)) stats.entity_records++;
            // Remember it the way the viewer will: same time stamp, same derivative estimate.
            MotionSample ns;
            ns.pos = t.pos; ns.vel = e.vel; ns.heading = t.heading; ns.flags = t.flags;
            ns.t_us = now - static_cast<uint64_t>(e.age_ms) * 1000;
            if (!same || ns.t_us > st.s.t_us) {
                if (same) estimate_derivatives(st.s, ns);
                st.s = ns;
            } else st.s.flags = ns.flags;
            if (e.has_meta) { st.meta_us = now; st.meta_ver = t.meta_ver; }
            st.meta_repeat = new_meta; // the description has to survive one lost packet too
            st.detail = t.detail; st.detail_used = used_detail; st.detail_repeat = new_detail;
            st.gen = t.gen;
            st.valid = true;
            st.sent_us = now;
            st.confirm = cand.why == 2 ? 1 : 0;
            st.acc = 0;
            st.gone = 0;
        }
        // Entities this viewer has left behind are forgotten, a few viewers per tick.
        if ((stats.ticks + static_cast<uint64_t>(vi)) % 128 == 0)
            ev.sweep([&](const View& x) { return now - x.seen_us > 3'000'000; });
        // An empty snapshot still goes out 20 times a second: it carries the clock echo.
        if (count == 0 && stats.ticks % 3 != 0) return;
        v.snap_seq++;
        w.patch_u8(kSnapshotCountOffset, static_cast<uint8_t>(count));
        stats.records += static_cast<uint64_t>(count);
        send_sealed(v, buf, w.size());
    }

    // Of players close together, one game populates the street and the others show its
    // pedestrians and traffic: the lowest slot that is not itself near a lower authority.
    // (A client without a game has none to show: it only has what no game stands near.)
    void assign_authority(uint64_t now) {
        elect_host(now);
        // 0: a game that can share its street, 1: no game, 2: nobody has said yet what it is,
        // 3: a game that does not (switched off, not in this build, or lost to a fault): never.
        auto turn_of = [&](int i) {
            const Ready& q = clients[static_cast<size_t>(i)].ready;
            if (q.kind == ClientKind::Headless) return 1;
            if (q.kind != ClientKind::Game) return 2;
            return !q.off && (q.on & q.can & ~q.lost & kAbleStreet) ? 0 : 3;
        };
        for (int turn = 0; turn < 4 * cfg.max_players; ++turn) {
            const int i = turn % cfg.max_players;
            if (turn_of(i) != turn / cfg.max_players) continue;
            Client& c = clients[static_cast<size_t>(i)];
            if (!c.active) continue;
            bool was = c.authority;
            c.authority = c.covered = false;
            if (!cfg.entities || !c.b.has_state || c.away || c.transit) { if (was) remove_all_owned(i, now, true); continue; } // a game that is not running populates nothing
            // Hysteresis: a player who gave way must be a fifth further off to take the street back.
            float rad = cfg.authority_radius * (was ? 1.0f : 1.2f);
            bool near_lower = false;
            for (int j = 0; j < cfg.max_players && !near_lower; ++j) {
                if (turn_of(j) == turn_of(i) ? j >= i : turn_of(j) > turn_of(i)) continue; // it comes after this one
                const Client& o = clients[static_cast<size_t>(j)];
                near_lower = o.active && o.authority && o.world == c.world && (o.b.pos - c.b.pos).length2() < rad * rad;
            }
            c.authority = !near_lower && turn_of(i) != 3;
            if (was && !c.authority) remove_all_owned(i, now, true); // its street goes; its parked car stays
        }
        // Who is not in charge of its street is told whether somebody fills it: only then does its
        // game clear away its own. A game that shares does; a client without one if it lists any.
        for (int i = 0; i < cfg.max_players; ++i) {
            Client& c = clients[static_cast<size_t>(i)];
            if (!c.active || c.authority || !c.b.has_state || c.transit) continue;
            for (int j = 0; j < cfg.max_players && !c.covered; ++j) {
                const Client& o = clients[static_cast<size_t>(j)];
                if (j == i || !o.active || !o.authority || o.world != c.world || (o.b.pos - c.b.pos).length2() >= cfg.authority_radius * cfg.authority_radius * 1.44f) continue;
                bool fills = turn_of(j) == 0;
                for (int k = 0; k < kMissionK0 && !fills; ++k) fills = owned[static_cast<size_t>(j) * kMaxOwned + static_cast<size_t>(k)].active;
                c.covered = fills;
            }
        }
    }

    void tick(uint64_t now) {
        stats.ticks++;
        kx_budget = 20;
        settle_all(now);
        flush_harm();
        if (stats.ticks % 15 == 1) assign_authority(now);
        const bool second = now - last_second_us >= 1'000'000;
        if (second) {
            last_second_us = now;
            later("second");
            // Once a minute while anyone is here: where the players are and how they are is the world too.
            if ((world_dirty || player_count > 0) && !cfg.world_file.empty() && now - last_save_us > static_cast<uint64_t>(std::max(cfg.autosave_s, 5)) * 1'000'000) save_world(now);
            for (auto it = signals.begin(); it != signals.end();) it = now > it->second.until_us ? signals.erase(it) : std::next(it);
            for (auto it = seen_connects.begin(); it != seen_connects.end();) it = now > it->second.until_us ? seen_connects.erase(it) : std::next(it);
            for (auto it = recent_hurt.begin(); it != recent_hurt.end();) it = now > it->second.until_us ? recent_hurt.erase(it) : std::next(it);
            for (auto it = join_buckets.begin(); it != join_buckets.end();) it = join_tokens(it->first, now) >= std::max(cfg.join_burst, 1) ? join_buckets.erase(it) : std::next(it);
            watch_marks();
            bool bad_bans = false;
            { std::lock_guard<std::mutex> lock(save_mu); std::swap(bad_bans, bans_bad); }
            if (bad_bans) logf("could not write %s", cfg.ban_file.c_str());
        }
        tombs.erase(std::remove_if(tombs.begin(), tombs.end(), [&](const Tomb& t) { return now > t.until_us; }), tombs.end());
        if (!world_tombs.empty()) world_tombs.erase(std::remove_if(world_tombs.begin(), world_tombs.end(), [&](const WorldTomb& t) { return now > t.until_us; }), world_tombs.end());
        for (auto it = grid.begin(); it != grid.end();) { // a cell nothing has stood in for ten seconds is let go (sooner, and the street would allocate it over and over)
            if (!it->second.spots.empty()) { it->second.spots.clear(); it->second.idle = 0; ++it; }
            else if (++it->second.idle > 600) it = grid.erase(it);
            else ++it;
        }
        for (int i = 0; i < cfg.max_players; ++i) {
            Client& c = clients[static_cast<size_t>(i)];
            if (!c.active) continue;
            bool stuck = c.choked;
            for (int lane = 0; lane < kLanes; ++lane) stuck |= !c.rel[lane].empty() && now - std::min(now, c.rel_wait_us[lane]) > 30'000'000; // it never acks
            if (stuck || (now > c.last_recv_us && now - c.last_recv_us > static_cast<uint64_t>(cfg.timeout_ms) * 1000)) { drop(i, true); continue; }
            if (c.dead) {
                // Not before its game knows: the last of its lost health is said in this life's
                // snapshots only, so a life that ended unseen would take nothing from it. Its game
                // then dies too, and says so, and only then is it brought back: a game whose player
                // never died would go on with the health it had, and the server with 100. One that
                // has no such thing to say (a bot, a game with its shots switched off, or one that
                // has told us that it cannot) is given a moment. A game that is loading has done
                // neither yet. Nobody waits for ever: 20 s after it knew, it is brought back anyway.
                const bool dies = c.ready.kind == ClientKind::Game && !c.ready.off && (c.ready.on & c.ready.can & ~c.ready.lost & kAbleDying) && now - c.knows_us < 20'000'000;
                if (now >= c.dead_until_us && !c.client_dead && !c.away && c.knows_us && (c.died || (!dies && now - c.knows_us >= 250'000))) {
                    if (!c.died && c.ready.kind == ClientKind::Game) logf("%s is brought back without having died in its own game: that did not let it", c.name.c_str());
                    revive(i, now);
                }
            } else if (second && c.health < 100 && cfg.regen_per_s > 0 && now - std::min(now, c.last_hit_us) > static_cast<uint64_t>(std::max(cfg.regen_after_ms, 0)) * 1000) {
                c.health = std::min(100, c.health + cfg.regen_per_s);
            }
            if (c.left_sid != kNoLink && now > c.left_until_us && !c.away) { free_sid(c.left_sid); c.left_sid = kNoLink; } // never listed, never taken
            for (Client::Taken& t : c.taken) if (t.on && now - std::min(now, t.seen_us) > 2'000'000) t.on = false; // its game let it go
            if (c.b.has_state && !c.transit) grid[cell_of(c.b.pos)].spots.push_back({c.b.pos, static_cast<uint16_t>(i), c.world});
            if (c.owned_n <= 0) continue;
            // A game that is not running lists nothing: its mission's things and the car it left
            // are kept where they were for a while, so a loading screen does not end a mission.
            const bool held = c.away && now - c.away_since_us < static_cast<uint64_t>(std::max(cfg.away_hold_s, 0)) * 1'000'000;
            for (int k = 0; k < kMaxOwned; ++k) {
                Owned& e = owned[static_cast<size_t>(i) * kMaxOwned + k];
                if (!e.active) continue;
                if (now - std::min(now, e.seen_us) > 1'000'000) {
                    if (!held || k < kMissionK0) { remove_owned(i, k, now); continue; } // its owner stopped listing it
                    e.b.vel = {};
                }
                grid[cell_of(e.b.pos)].spots.push_back({e.b.pos, e.sid, c.world});
            }
        }
        for (size_t i = orphan0(); i < owned.size(); ++i) { // cars nobody owns, and what a script put there
            Owned& e = owned[i];
            if (!e.active) continue;
            if (e.until_us && now > e.until_us) { remove_at(i, now); continue; }
            e.b.sample_us = now; // it stands: never stale
            grid[cell_of(e.b.pos)].spots.push_back({e.b.pos, e.sid, e.world});
        }
        for (int w = 0; w <= kEverywhere; ++w) {
            Mission& mission = missions[static_cast<size_t>(w)];
            if (mission.state == MissionSt::None) continue;
            if (mission.state != MissionSt::Running) { if (now - mission.ended_us > 15'000'000) mission_set(w, mission.owner, MissionSt::None, 0, false, "", "", now, true); continue; } // its outcome has been shown long enough
            // A player's mission its game has stopped speaking of is over (not while that game is on a loading screen).
            if (mission.owner >= 0 && cfg.mission_quiet_s > 0 && !clients[static_cast<size_t>(mission.owner)].away && !clients[static_cast<size_t>(mission.owner)].transit &&
                now - std::min(now, mission.heard_us) > static_cast<uint64_t>(cfg.mission_quiet_s) * 1'000'000)
                mission_set(w, mission.owner, MissionSt::Over, mission.stage, false, mission.name, "no word from its game", now, true);
        }
        uint64_t t_grid = now_us(), t_rep = 0, t_rest = 0;
        stats.phase_us[1] += t_grid - now;
        for (int i = 0; i < cfg.max_players; ++i) {
            Client& c = clients[static_cast<size_t>(i)];
            if (!c.active) continue;
            const uint64_t r0 = now_us();
            c.tick_bytes = std::exchange(c.ask_bytes, 0);
            const size_t budget = tick_budget();
            uint8_t many[kMaxDatagram];
            size_t many_n = 0;
            const auto send_many = [&] { if (many_n) send_sealed(c, many, many_n); many_n = 0; };
            // The reliable lanes first, in their order (session, combat, chat): what is not acked
            // is sent again every 100 ms, a few at a time, with at most half the tick's budget so
            // the snapshot still goes. Chat waits for a tick that has a quarter of it to spare.
            for (int lane = 0; lane < kLanes; ++lane) {
                RelQueue& q = c.rel[lane];
                if (q.empty() || now <= c.rel_sent_us[lane] || now - c.rel_sent_us[lane] <= 100'000) continue;
                if (lane == kLaneChat && c.tick_bytes + many_n > budget / 4) continue;
                if (lane != kLaneSession) shed_expired(c, lane, now);
                if (q.empty()) continue;
                c.rel_sent_us[lane] = now;
                for (size_t k = 0; k < std::min<size_t>(16, q.size()); ++k) {
                    if ((k || lane) && c.tick_bytes + many_n > budget / 2) break;
                    RelOut& m = q.at(k);
                    m.sent = true;
                    uint8_t one[kMaxText + kMaxName + 64];
                    Writer w(one, sizeof one);
                    put_reliable(w, m.id, m.kind, m.player, {m.name, m.name_len}, m.other, m.value, {m.text, m.text_len}, m.damage, m.life, m.hp);
                    if (many_n + w.size() + kSealOverhead > sizeof many) send_many();
                    if (!many_n) { Writer head(many, sizeof many); begin(head, Msg::Reliable); many_n = head.size(); }
                    std::memcpy(many + many_n, one, w.size());
                    many_n += w.size();
                }
            }
            send_many();
            const uint64_t r1 = now_us();
            replicate(i, now);
            const uint64_t r2 = now_us();
            relay_shots(i, budget);
            t_rep += r2 - r1;
            t_rest += r1 - r0 + (now_us() - r2);
        }
        stats.phase_us[2] += t_rep; stats.phase_us[3] += t_rest;
        shot_count = 0;
        const uint64_t f0 = now_us();
        sock.flush();
        stats.phase_us[4] += now_us() - f0;
        // Everyone has been told of this tick: now the scripts and the admin.
        run_aside(now);
        // What scripts asked for.
        if (!kicks.empty()) {
            std::vector<Kick> todo;
            todo.swap(kicks);
            for (const Kick& k : todo) if (clients[static_cast<size_t>(k.slot)].active && clients[static_cast<size_t>(k.slot)].token == k.token) kick(k.slot, k.ban, now);
        }
        sock.flush();
    }

    bool start() {
        if (!cookie_ok) { start_error = "no random numbers from the system: cannot make the handshake's key"; return false; }
        if (const int least = min_client_kbps(cfg.tick_rate); cfg.max_client_kbps < least) {
            start_error = "a budget of " + std::to_string(cfg.max_client_kbps) + " kbps per player cannot carry one whole update at " + std::to_string(cfg.tick_rate) + " ticks a second: at least " + std::to_string(least) + " (--kbps), or a lower --tick-rate";
            return false;
        }
        if (!load_key()) { start_error = "cannot read or write the key file " + cfg.key_file; return false; }
        if (!cfg.world_file.empty()) {
            const World::Load got = world.load(cfg.world_file);
            if (got == World::Load::NotOurs) { start_error = cfg.world_file + " is not a world file of this server: not touching it"; return false; }
            if (got == World::Load::Unreadable) { start_error = cfg.world_file + " is there and cannot be read: not starting a new world over it"; return false; }
            if (got == World::Load::Newer) { start_error = cfg.world_file + " was written by a newer version of this server (this one knows format " + std::to_string(World::kVersion) + "): not touching it"; return false; }
            // Anything the next save would lose is put by first, and the server does not start without that copy.
            const bool damaged = got == World::Load::Cut, older = got == World::Load::Ok && world.file_version < World::kVersion;
            if (damaged || older) {
                const std::string kept = World::copy_aside(cfg.world_file, damaged ? ".cut" : ".v" + std::to_string(world.file_version));
                if (kept.empty()) { start_error = cfg.world_file + (damaged ? " ends early" : " is of an older format") + " and no copy of it could be made beside it: not starting, the first save would write over it"; return false; }
                if (damaged) say_log(cfg.world_file + " ends early (a write that was cut short?): starting with what could be read; the file as it was is kept as " + kept);
                else say_log(cfg.world_file + " is of an older format: it is written in the new one from now on, and kept as it was as " + kept);
            } else if (got == World::Load::None) say_log("no world file yet at " + cfg.world_file + ": starting a new world");
        }
        for (auto it = world.vars.begin(); it != world.vars.end();) it = valid_name(it->first) && valid_value(it->second) ? std::next(it) : world.vars.erase(it);
        disk = world; // the saver's copy, once: from here on it is told only what changes
        load_bans();
        if (!cfg.scripts.empty() || !cfg.script_text.empty()) {
            script = std::make_unique<Script>(*this);
            script->set_handler_limit(cfg.script_handler_ms);
            std::string err;
            if (!cfg.script_text.empty() && !script->load_text(cfg.script_text, "script", err)) { start_error = "script: " + err; return false; }
            for (const std::string& path : cfg.scripts)
                if (!script->load_file(path, err)) { start_error = "script " + path + ": " + err; return false; }
        }
        if (!sock.open(cfg.bind, cfg.port)) { start_error = "cannot bind " + (cfg.bind.empty() ? std::string("every address") : cfg.bind) + ", port " + std::to_string(cfg.port); return false; }
        return true;
    }
};

Server::Server(ServerConfig cfg) : d_(std::make_unique<Impl>(std::move(cfg))) {}
Server::~Server() = default;
bool Server::start() { return d_->start(); }
std::string Server::error() const { return d_->start_error; }
void Server::command(const std::string& line) { std::lock_guard<std::mutex> lock(d_->cmd_mu); if (d_->cmds.size() < 256) d_->cmds.push_back(line); }
std::string Server::public_key() const { return to_hex(d_->pk, 32); }
const ServerStats& Server::stats() const { return d_->stats; }
uint16_t Server::port() const { return d_->sock.port(); }

void Server::run(const std::atomic<bool>& stop) {
    const uint64_t period = 1'000'000u / static_cast<uint64_t>(d_->cfg.tick_rate);
    uint64_t next = now_us() + period;
    uint64_t recv_work = 0;
    const uint64_t slice = std::min<uint64_t>(4000, period / 4); // reading packets takes no longer than this at a time
    if (d_->script) d_->script->emit("start");
    while (!stop.load(std::memory_order_relaxed)) {
        uint64_t now = now_us();
        if (now < next) {
            // Packets are read as they arrive, not only at the tick.
            pollfd pfd{d_->sock.fd(), POLLIN, 0};
            uint64_t wait = std::min<uint64_t>(next - now, 50'000);
            timespec ts{0, static_cast<long>(wait * 1000)};
            if (ppoll(&pfd, 1, &ts, nullptr) > 0) {
                uint64_t t0 = now_us();
                d_->drain(std::min(next, t0 + slice));
                recv_work += now_us() - t0;
            }
            continue;
        }
        uint64_t t0 = now_us();
        d_->drain(t0 + slice);
        d_->tick(now_us()); // after the drain: no packet handled above is newer than the tick's time
        uint64_t t1 = now_us();
        auto work = static_cast<uint32_t>(std::min<uint64_t>(t1 - t0 + recv_work, 0xFFFFFFFFu));
        d_->stats.phase_us[0] += recv_work; // (the drain just before the tick is counted with the tick's own phases' remainder)
        auto& tu = d_->stats.tick_us; // the newest million ticks (4.6 hours at 60 Hz): a server left running does not grow
        if (tu.size() < (1u << 20)) tu.push_back(work); else tu[d_->stats.ticks & ((1u << 20) - 1)] = work;
        if (t0 - next > 2000 || t1 - t0 > period) d_->stats.late_ticks++;
        recv_work = 0;
        next += period;
        if (t1 > next + 5 * period) next = t1 + period; // overloaded: skip ticks, never spiral
    }
    { // commands that came in with the order to stop are still answered
        std::vector<std::string> todo;
        { std::lock_guard<std::mutex> lock(d_->cmd_mu); todo.swap(d_->cmds); }
        for (std::string& line : todo) d_->admin.push_back(std::move(line));
        for (const std::string& line : d_->admin) d_->run_command(line, now_us());
        d_->admin.clear();
    }
    for (int i = 0; i < d_->cfg.max_players; ++i) d_->drop(i, true, Bye::Closing);
    d_->sock.flush();
    for (const uint64_t until = now_us() + 2'000'000; !d_->events.empty() && now_us() < until;) d_->tell_one(); // what scripts have not been told yet
    if (d_->script) d_->script->emit("stop");
    if (!d_->cfg.world_file.empty()) d_->save_world(now_us(), true);
    d_->wait_saver(); // the bans too
    if (d_->bans_bad) d_->logf("could not write %s", d_->cfg.ban_file.c_str());
}

} // namespace mp
