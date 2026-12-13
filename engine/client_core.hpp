// The game-independent half of a client: handshake, clock sync, sending the local
// player's state, and keeping predicted replicas of the others. The benchmark's
// headless clients and the future game adapter both sit on this class; it does no
// I/O of its own (the owner passes packets in and gives it a send function).
#pragma once
#include "messages.hpp"
#include "predictor.hpp"

#include <array>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace mp {

struct ClientConfig {
    std::string name = "player";
    Model model = Model::Auto;
    float max_extrapolation_s = 0.25f; // beyond the connection's own delay (see horizon())
    float smoothing_rate = 12.0f; // 1/s: how fast a correction's visual offset decays
    std::string password;         // the server's password, if it has one
    std::string server_key;       // the server's public key in hex: when set, no other server is accepted
    std::string identity;         // this player's own secret key, 64 hex digits (empty: none): a server keeps a name's saved place for the key that first used it
    // Who walks is drawn a moment late, on the way it really went, and not ahead of its newest
    // sample: what a game says of a walker's speed shakes by half from frame to frame, and
    // carrying that forward shakes the picture. Cars are always carried forward.
    bool walk_late = false;
    bool adaptive_horizon = true; // shorten a replica's extrapolation while its motion proves hard to foresee (Replica::horizon_f)
};

// What the server says of the session's mission (messages.hpp: RelKind::Mission).
struct MissionView {
    MissionSt state = MissionSt::None;
    bool cutscene = false;
    uint8_t stage = 0;
    uint16_t serial = 0, owner = kNoLink; // owner: whose game runs it (kNoLink: a server script)
    std::string name, goal;
};

// A place a server script shows (messages.hpp: RelKind::Mark).
struct MarkView {
    MarkKind kind = MarkKind::None;
    uint16_t gen = 0; // which setting of that number this is
    uint8_t world = 0;
    Vec3 pos;
    float radius = 0;
    std::string label;
};

// The last places of someone on foot, and how late it is drawn (ClientConfig::walk_late): as
// late as its samples come, so that there is nearly always a newer one to walk towards.
struct WalkPath {
    static constexpr int kMost = 24;
    struct Step { uint64_t t_us = 0; Vec3 pos; float heading = 0; };
    std::array<Step, kMost> step;
    int n = 0, newest = -1;
    float want_s = 0.1f, late_was_s = 0.1f; // how late it is to be drawn, and how late it was
    uint64_t late_us = 0;                   // at this local time: in between it changes slowly
    const Step& back(int i) const { return step[static_cast<size_t>((newest - i + kMost) % kMost)]; } // 0: the newest
    void clear() { n = 0; newest = -1; }
    void push(const Step& s) { newest = (newest + 1) % kMost; step[static_cast<size_t>(newest)] = s; n = std::min(n + 1, kMost); }
};

// A player (index = its slot) or something a player owns (index = the id the server gave it, from kEntityBase up).
struct Replica {
    bool valid = false;
    bool joined = false;   // players: the server has introduced it (its name and generation are known)
    bool has_meta = false; // what it is (model, vehicle, seat) has arrived
    uint8_t gen = 0;
    MotionSample sample;
    Vec3 offset;                // rendered minus predicted at the last correction
    float heading_offset = 0;   // the same for the heading
    uint64_t offset_local_us = 0;
    uint64_t updated_local_us = 0;
    Meta meta;
    Detail detail;
    uint64_t projectile_ctr = 0;
    uint64_t intro_ctr = 0;     // the sealed packet that introduced this player
    std::string name;
    // How far past its newest sample this replica may be carried, as a share of the
    // connection's horizon (1: all of it). It shrinks at once when prediction proved wrong,
    // or the thing turns or speeds up hard (down to 50 ms), and grows back while it moves steadily.
    float err_m = 0;        // recent prediction error per second carried forward (moving average), m/s
    float horizon_f = 1.0f;
    WalkPath path;
    float corrected_m = 0;  // how far the newest sample moved it from where it was drawn (teleports: 0)
};

// The replicas by id. Players sit in a small array; what players own (ids from kEntityBase
// up, a wide and mostly empty range) in a map that holds only what is near. Reading any id
// is safe: one that is not there reads as an empty replica.
class Replicas {
public:
    size_t size() const { return 65536; }
    const Replica& operator[](size_t id) const {
        if (id < kEntityBase) return id < players_.size() ? players_[id] : empty_;
        auto it = owned_.find(static_cast<uint16_t>(id));
        return it == owned_.end() ? empty_ : it->second;
    }

private:
    friend class ClientCore;
    Replica& make(uint16_t id) {
        if (id >= kEntityBase) return owned_[id];
        if (players_.size() <= id) players_.resize(static_cast<size_t>(id) + 1);
        return players_[id];
    }
    std::vector<Replica> players_;
    std::unordered_map<uint16_t, Replica> owned_;
    Replica empty_;
};

class ClientCore {
public:
    using SendFn = std::function<void(const uint8_t*, size_t)>;
    // Called for every accepted record: id, the replica after the update, the previous update's local time (0: first).
    using RecordFn = std::function<void(uint16_t, const Replica&, uint64_t)>;
    using HitFn = std::function<void(uint16_t shooter, uint16_t victim)>;
    using DamageFn = std::function<void(uint8_t life, int damage)>;
    using ShotFn = std::function<void(const Shot&, uint64_t)>;
    using TextFn = std::function<void(const std::string& text)>;
    // What became of the line given to send_chat. Sent: the server took it; `missed` players were not sent it (their queues are full).
    using ChatEndFn = std::function<void(ChatEnd how, int missed)>;
    using UseEndFn = std::function<void(int mark, UseEnd how)>; // what became of a send_use
    // The server put us in another seat of the car than the one we said (someone was heard in
    // it first). Seat 0: it is full, and the others see us in no car. Told once for each seat we say.
    using SeatFn = std::function<void(uint16_t car, uint8_t seat)>;
    using VarFn = std::function<void(const std::string& key, const std::string& value)>;
    // A ped this game owns (its index, its generation as we listed it) was hurt in `attacker`'s game: `amount` health,
    // kHarmKill: killed. `hp`: its health as the server now keeps it (-1: the server was never told its health).
    using HarmFn = std::function<void(int k, uint8_t gen, uint16_t attacker, int amount, int hp)>;
    using MissionFn = std::function<void(const MissionView&)>;
    using MarkFn = std::function<void(int mark)>; // it was set, changed or taken away: see marks()
    // Another player (slot `holder`) took the street car this game lists at index `k`
    // (generation `gen`): it is now that player's car, replica id `id`. The server no longer
    // hears that entry. Stop listing it and let the game's own car go, or keep it as the
    // stand-in for `id` (the player's car arrives as that id in its record's meta.car).
    using GivenFn = std::function<void(int k, uint8_t gen, uint16_t id, uint16_t holder)>;
    // The server's id for the car we drive changed (kNoLink: none): after getting into a car
    // shown here (meta.car named it), this is that id when the server gave it to us.
    using CarFn = std::function<void(uint16_t id)>;

    ClientCore(ClientConfig cfg, uint64_t nonce, SendFn send);

    void on_packet(const uint8_t* data, size_t len, uint64_t local_now_us);
    void update(uint64_t local_now_us); // resends and expiry, even when no packets arrive
    void send_state(uint64_t local_now_us, Vec3 pos, Vec3 vel, float heading, uint8_t flags, const Meta& meta = {}, const Detail& detail = {});
    // The street pedestrians and vehicles this game owns, all of them each time (at most
    // kMaxOwned; sent in as many datagrams as that takes): what is left out is gone within a
    // second. The server listens only while authority() is true, except for index kParkedK
    // (the car this player left), which it always hears.
    void send_entities(uint64_t local_now_us, const OwnedEntity* list, int count);
    // A shot along `dir` from `origin`. The server decides what it hit, against where the
    // others were when this client saw them, and answers with a hit event if any.
    // reach_m: how far the bullet went before the world stopped it, as the game says (0: not known).
    // `reach_m`: how far it got in this game (0: not known); `wall`: what stopped it there is the map itself.
    void send_fire(uint64_t local_now_us, Vec3 origin, Vec3 dir, float reach_m = 0, uint32_t weapon = 0, bool wall = false);
    void lose_next(int n) { lose_ = n; } // for tests: the next n packets sent are lost on the way
    // One step in the life of a thrown or launched thing: `pid` is this game's number for it
    // (1..255, not used again while the last eight are remembered), Flying with its velocity
    // while it lasts, then once Exploded (`aux`: the explosion's type; only if the game saw it
    // blow up), Ended (it went without an explosion) or Lost (the game cannot tell). The end is
    // said again until the server has answered, two seconds at most.
    void send_projectile(uint8_t pid, ShotKind kind, uint8_t aux, uint32_t weapon, Vec3 pos, Vec3 vel);
    // What this game says of the mission it runs (nothing while another's is running: the
    // server hears only whoever started the one it has). Said again until the server agrees.
    void report_mission(MissionSt state, uint8_t stage, bool cutscene, const std::string& name, const std::string& goal);
    void disconnect();
    bool send_chat(const std::string& text);
    // Proposes a world variable (the host's time of day, weather). Asked again a few times
    // until the server says the same; the server may refuse (not the host, a script's veto).
    void set_var(const std::string& key, const std::string& value);
    // This game hurt another player's ped (a street pedestrian, a mission's actor) it shows
    // as replica `id`: `amount` health, or killed. The server tells the owner, whose game
    // does it to the real one. Said five times over half a second; totals, so repeats are safe.
    // `cause`: what this player did (the server hears nothing else, and checks it saw as much).
    void harm(uint16_t id, int amount, bool killed, Cause cause);
    // What this client's game can do (messages.hpp: Ready). Said again when it changes, and
    // now and then; the server's `ready` command shows it.
    void report_ready(const Ready& r);
    // The player pressed the use key inside mark `mark` (a MarkKind::Use in this world).
    // Said again until the server answers (two seconds at most); the answer comes through the
    // use hook. False: not sent (no such mark, or the press before it has no answer yet).
    bool send_use(int mark);

    // The server asks this game whether a wall stands between two points (messages.hpp: LookMsg).
    // Once a frame: `look` says what is seen, for at most `most` of them; the answers go out.
    // (Not a hook: packets also come in while the game runs no frames, and cannot be asked.)
    void answer_looks(uint64_t local_now_us, int most, const std::function<Sight(const LookMsg&)>& look);

    bool connected() const { return state_ == St::Active; }
    bool rejected() const { return state_ == St::Rejected; }
    Refusal refusal() const { return refusal_; }            // once rejected(): why,
    std::string refusal_line() const { return refusal_words_.empty() ? refusal_text(refusal_) : refusal_words_; } // in words (a script's own, if it gave any)
    bool closed() const { return state_ == St::Closed; }
    bool wrong_server_key() const { return pin_failed_; }
    bool street_elsewhere() const { return covered_; }      // another player's game populates the street here
    bool authority() const { return authority_; }           // this game populates its street; otherwise it shows another's
    bool host() const { return host_; }                     // the session's host: its time and weather are everyone's
    uint8_t life() const { return life_; }
    int health() const { return health_; }                  // 0..100 as the server keeps it
    bool dead() const { return state_ == St::Active && have_health_ && health_ == 0; }
    Bye bye() const { return bye_; }                        // once closed(): why the server ended it
    int max_street() const { return max_street_; }          // how many street things the server takes from us (indices below this)
    bool has_spawn() const { return has_spawn_; }           // the server's saved world knew this name
    Vec3 spawn_pos() const { return spawn_; }
    float spawn_heading() const { return spawn_heading_; }
    const std::map<std::string, std::string>& vars() const { return vars_; }
    uint8_t server_protocol() const { return server_protocol_; } // not 0: the server speaks this other version
    uint64_t late_hits() const { return late_hits_; } // hit markers not shown: they came over a second late
    uint64_t last_recv_us() const { return last_recv_us_; } // local time of the last packet the server proved it sent
    uint16_t id() const { return id_; }
    // The server's id for the car we drive or left (kNoLink: none). To take a car shown here
    // (another player's left car, a street car of another game), send_state with meta.car = its
    // replica id, at the wheel (seat 0): the server gives it to us if it is near and of that model.
    uint16_t my_car() const { return my_car_; }
    const MissionView& mission() const { return mission_; }
    const std::map<int, MarkView>& marks() const { return marks_; }  // all of them: show those of world()
    uint8_t world() const { return world_; }                // which of the server's worlds we are in
    uint8_t epoch() const { return epoch_; }                // changes with every move between worlds
    uint16_t ride() const { return ride_; }                 // the car the others see us in as a passenger (kNoLink: none),
    uint8_t seat() const { return seat_; }                  // and the seat (0: that car was full)
    // The id of what `owner` lists at its index `k`, if it is shown here (kNoLink: it is not).
    uint16_t find_owned(uint16_t owner, int k) const {
        auto it = owned_key_.find(static_cast<uint32_t>(owner) * kMaxOwned + static_cast<uint32_t>(k));
        return it == owned_key_.end() ? kNoLink : it->second;
    }
    float rtt_ms() const { return rtt_ms_; }
    bool clock_ready() const { return clock_ready_; }
    uint64_t server_time(uint64_t local_now_us) const { return static_cast<uint64_t>(static_cast<int64_t>(local_now_us) + offset_us_); }

    const Replicas& replicas() const { return replicas_; }             // by id
    const std::vector<uint16_t>& live() const { return live_; }        // the ids whose replica is valid: walk these
    // Where to draw a replica now: prediction (or, on foot with walk_late, where it was a moment
    // ago) plus the decaying correction offset.
    Vec3 render_pos(const Replica& r, uint64_t local_now_us) const;
    float render_heading(const Replica& r, uint64_t local_now_us) const;
    Vec3 render_vel(const Replica& r, uint64_t local_now_us) const; // how fast what is drawn moves
    float late_by(const Replica& r, uint64_t local_now_us) const;   // how long ago, in seconds, it was where it is drawn (0: carried forward to now)
    void set_record_hook(RecordFn fn) { on_record_ = std::move(fn); }
    void set_hit_hook(HitFn fn) { on_hit_ = std::move(fn); }
    void set_damage_hook(DamageFn fn) { on_damage_ = std::move(fn); }
    void set_shot_hook(ShotFn fn) { on_shot_ = std::move(fn); }
    void set_text_hook(TextFn fn) { on_text_ = std::move(fn); }
    void set_chat_end_hook(ChatEndFn fn) { on_chat_end_ = std::move(fn); }
    void set_use_hook(UseEndFn fn) { on_use_ = std::move(fn); }
    void set_seat_hook(SeatFn fn) { on_seat_ = std::move(fn); }
    void set_var_hook(VarFn fn) { on_var_ = std::move(fn); }
    void set_harm_hook(HarmFn fn) { on_harm_ = std::move(fn); }
    // A thing was thrown or launched, first seen at `pos`. (Without it, the first place send_projectile is told is taken.)
    void launch_projectile(uint8_t pid, Vec3 pos);
    void set_mission_hook(MissionFn fn) { on_mission_ = std::move(fn); }
    void set_world_hook(std::function<void(uint8_t world)> fn) { on_world_ = std::move(fn); } // we were moved to another world: nothing heard of before is there
    void set_mark_hook(MarkFn fn) { on_mark_ = std::move(fn); }
    void set_given_hook(GivenFn fn) { on_given_ = std::move(fn); }
    void set_car_hook(CarFn fn) { on_car_ = std::move(fn); }

private:
    enum class St { Hello, Connect, Active, Rejected, Closed };
    void on_snapshot(Reader& r, uint64_t now, uint64_t ctr);
    void on_reliable(Reader& r, uint64_t ctr);
    void take_reliable(ReliableMsg& m, uint64_t ctr);
    void on_answer(Reader& r);
    void on_look(Reader& r, uint64_t now);
    void send_saw(uint32_t id, Sight saw);
    uint32_t tok() const { return wire_token(token_, epoch_); } // what our messages carry
    void drop_signals(uint16_t from);
    bool over_a_second_old(const std::string& stamp) const;     // a combat event's `name`: when it happened
    void send_sealed(const uint8_t* plain, size_t n, size_t prefix);
    int lose_ = 0;
    // How far past its sample time a replica is carried forward. A state is already a
    // round trip old when it is drawn, through nobody's fault: that much is allowed on top,
    // or every viewer on a slow line would see the others freeze between updates.
    float horizon() const { return cfg_.max_extrapolation_s + std::min(rtt_ms_ * 0.001f, 0.35f); }
public:
    // This replica's own horizon: the connection's, shortened while its motion is hard to foresee.
    float horizon_of(const Replica& r) const { return std::max(kMinHorizon, horizon() * r.horizon_f); }
    static constexpr float kMinHorizon = 0.05f;
private:
    bool walks_late(const Replica& r) const { return cfg_.walk_late && r.path.n > 0 && !(r.sample.flags & kFlagVehicle); }
    Vec3 plain_pos(const Replica& r, uint64_t now) const;      // without the correction offset
    float plain_heading(const Replica& r, uint64_t now) const;
    WalkPath::Step walked(const Replica& r, uint64_t t_us) const;
    void walk_on(Replica& r, bool jump, uint64_t now);
    void clear_replica(uint16_t id, bool forget = false);
    void hide_replica(uint16_t id);

    ClientConfig cfg_;
    uint64_t nonce_;
    SendFn send_;
    RecordFn on_record_;
    HitFn on_hit_;
    DamageFn on_damage_;
    ShotFn on_shot_;
    TextFn on_text_;
    ChatEndFn on_chat_end_;
    UseEndFn on_use_;
    SeatFn on_seat_;
    VarFn on_var_;
    HarmFn on_harm_;
    MissionFn on_mission_;
    std::function<void(uint8_t)> on_world_;
    MarkFn on_mark_;
    GivenFn on_given_;
    CarFn on_car_;
    std::map<int, MarkView> marks_;
    uint8_t world_ = 0, epoch_ = 0;
    uint64_t epoch_ctr_ = 0; // the sealed packet that told us of this epoch
    uint16_t ride_ = kNoLink, claim_car_ = kNoLink; // claim_: the passenger's seat we say we are in, since state claim_seq_
    uint8_t seat_ = 0, claim_seat_ = 0, told_seat_ = 0xFF;
    uint32_t claim_seq_ = 0;
    Refusal refusal_ = Refusal::Unknown;
    std::string refusal_words_;
    uint32_t use_seq_ = 0;
    static constexpr int kAskTries = 20; // every 100 ms
    struct Using { UseMsg m; int tries = 0; uint64_t sent_us = 0; } using_; // tries: left to go (0: nothing is asked)
    struct Ending { ProjectileMsg m; int tries = 0; uint64_t sent_us = 0, launched_us = 0; };
    struct Launch { uint8_t pid = 0; Vec3 from; uint64_t us = 0; } launches_[16]; // what we threw that has not ended yet (us 0: none)
    uint64_t update_us_ = 0; // the last update()
    std::vector<Ending> endings_; // projectiles that ended, the server not having answered yet
    struct Asked { LookMsg m; uint64_t us = 0; };
    std::vector<Asked> looks_;                   // asked, and not looked at yet
    struct Seen { uint32_t id = 0; Sight saw = Sight::Unknown; } seen_[32]; // the last answers: a question said again gets the same one
    uint32_t seen_n_ = 0;
    ReadyMsg ready_;
    int ready_tries_ = 0;
    uint64_t ready_sent_us_ = 0;
    uint64_t late_hits_ = 0;
    MissionView mission_;
    uint8_t mission_epoch_ = 0;               // of which of our moves between worlds that is
    std::optional<ReliableMsg> mission_next_; // one of a world whose first snapshot is not here yet
    void take_mission(const ReliableMsg& m);
    struct MissionOut { MissionMsg m; int tries = 0; uint64_t sent_us = 0; bool used = false; } mission_out_;
    uint16_t my_car_ = kNoLink;
    std::unordered_map<uint32_t, uint16_t> owned_key_; // owner * kMaxOwned + k -> id, for what is shown here
    void forget_key(uint16_t id, const Meta& m);
    // Two more copies of a change, then a refresh in case all three were lost. No
    // extra bytes for a client that has never sent details.
    struct DetailOut {
        Detail detail;
        VehicleLook look;
        uint64_t model = 0, car = 0, sent_us = 0;
        uint8_t gen = 0, tries = 0;
        bool used = false;
        bool due(uint64_t now, uint64_t model, uint64_t car, uint8_t gen, const Detail& d, const VehicleLook& l);
    };
    // The server has forgotten what we listed (another world, or the street is ours only now): told whole with the next list.
    void say_owned_again() { for (DetailOut& d : owned_detail_) if (d.used) { d.tries = 3; d.sent_us = 0; } }
    DetailOut player_detail_, owned_detail_[kMaxOwned];
    std::string chat_text_;
    uint32_t chat_seq_ = 0;
    uint64_t chat_sent_us_ = 0;
    int chat_tries_ = 0;
    struct Harmed { uint8_t gen = 0; uint16_t total = 0; int tries = 0; uint64_t sent_us = 0; Cause cause = Cause::Unknown; };
    std::unordered_map<uint16_t, Harmed> harmed_; // by replica id: totals must survive leaving its area
    std::unordered_set<uint16_t> pending_harm_; // only ids that still need resends
    std::map<std::string, std::string> vars_;
    struct Ask { std::string value; int tries = 0; uint64_t sent_us = 0; };
    std::map<std::string, Ask> asks_; // world variables proposed and not yet confirmed
    bool host_ = false, have_health_ = false, has_spawn_ = false;
    uint8_t life_ = 0;
    std::unordered_map<std::string, uint16_t> signal_from_; // signals ("ev.") a player's game said: whose
    uint16_t hurt_seen_ = 0; // SnapshotHeader::hurt, as far as it was told to on_damage_
    int health_ = 100, max_street_ = kMissionK0;
    Bye bye_ = Bye::Gone;
    Vec3 spawn_;
    float spawn_heading_ = 0;
    uint8_t secret_[32] = {}, pub_[32] = {}, server_pub_[32] = {};
    Session sess_;
    bool have_key_ = false, pin_failed_ = false, authority_ = false, covered_ = false;
    uint8_t server_protocol_ = 0;
    uint64_t last_recv_us_ = 0;
    St state_ = St::Hello;
    uint64_t cookie_ = 0;
    uint64_t last_handshake_us_ = 0;
    uint64_t connect_since_us_ = 0;
    uint16_t id_ = 0;
    uint32_t token_ = 0;
    uint32_t seq_ = 0, projectile_seq_ = 0;
    FireMsg fire_again_; // a shot is sent twice, 20 ms apart: one lost packet does not lose it (the server takes the first)
    uint64_t fire_again_us_ = 0;
    uint32_t last_snap_seq_ = 0;
    uint64_t next_replica_sweep_us_ = 0;
    uint16_t rel_ack_[kLanes] = {};
    static constexpr size_t kRelHeld = 32; // reliable messages that came before their turn, per lane
    struct Held { bool used = false; uint64_t ctr = 0; ReliableMsg m; };
    std::array<Held, kRelHeld> held_[kLanes];
    void apply_reliable(const ReliableMsg& m, uint64_t ctr);
    // clock: the offset of the lowest-RTT sample of the last 16, slewed in
    struct ClockSample { int64_t rtt; int64_t offset; };
    ClockSample clock_[16] = {};
    int clock_n_ = 0;
    uint64_t clock_at_ = 0; // the local time of the last sample: what a long frame left waiting counts as one
    int64_t offset_us_ = 0;
    bool clock_ready_ = false;
    float rtt_ms_ = 0;
    Replicas replicas_;
    std::vector<uint16_t> live_;
};

} // namespace mp
