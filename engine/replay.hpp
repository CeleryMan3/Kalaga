// One player's doings, done again a few seconds later by another client: where it walked and
// drove, which car it got into and in which seat, what it held, and the car it left standing.
// With one game open that is a second player doing everything the game can do. mp-bot runs it.
// No I/O: the owner feeds it replicas and calls step() as often as it sends states.
#pragma once
#include "client_core.hpp"
#include "track.hpp"

#include <functional>

namespace mp {

struct ReplayConfig {
    float delay_s = 3.0f;
    Vec3 offset{2, 0, 0};       // beside the path, not on it: two bodies in one place push each other about
    float car_beside = 0;       // at the wheel: this far to the right of the path instead (0: by `offset` too)
    bool take_cars = false;     // on foot beside a car someone left: get in, drive it a few metres and back, and leave it
    float drive_s = 2.0f;       // how long each way
};

class Replay {
public:
    enum class Mode { Waiting, Foot, Driving, Riding, Borrowing };
    static const char* mode_name(Mode m) {
        static constexpr const char* names[] = {"waiting", "on foot", "driving", "riding", "borrowing"};
        return names[static_cast<int>(m)];
    }
    struct Counts { int boarded = 0, left = 0, rides = 0, claims = 0, given = 0, refused = 0, lost = 0, jumps = 0; };

    explicit Replay(ReplayConfig cfg) : cfg_(cfg) {}
    std::function<void(const std::string&)> say;

    Mode mode() const { return mode_; }
    Vec3 pos() const { return pos_; }
    uint16_t car() const { return claim_; }
    const Counts& counts() const { return n_; }
    size_t recorded() const { return track_.size(); }
    // The one it follows is someone else now, or this client has a new session.
    void reset() { track_.clear(); mode_ = Mode::Waiting; has_left_ = false; claim_ = kNoLink; placed_ = false; played_us_ = 0; listed_ = false; borrow_from_us_ = 0; }

    // Every record of the player it follows; also before every step, for what changed without a new sample.
    void record(const Replica& r, uint64_t server_now_us) {
        MotionSample s = r.sample;
        s.flags = static_cast<uint8_t>(s.flags & (kFlagVehicle | kFlagTeleport | kFlagDead));
        const Extra x{r.has_meta ? r.meta : Meta{}, r.detail};
        if (!track_.empty() && s.t_us <= track_.back().s.t_us) {
            const auto& last = track_.back();
            const uint8_t seen = static_cast<uint8_t>(last.s.flags & ~kFlagTeleport), is = static_cast<uint8_t>(s.flags & ~kFlagTeleport);
            if (last.extra == x && seen == is) return;
            s.t_us = last.s.t_us + 1;
            s.flags = is;
        }
        track_.push(s, x);
        const uint64_t keep = static_cast<uint64_t>(cfg_.delay_s * 1e6f) + 1'000'000;
        track_.trim(server_now_us > keep ? server_now_us - keep : 0, 20'000);
    }

    // Sends this moment's state (and the car it left, ten times a second). False: there is nothing to play yet.
    bool step(uint64_t local_now_us, ClientCore& core) {
        const uint64_t server_now = core.server_time(local_now_us), back = static_cast<uint64_t>(cfg_.delay_s * 1e6f);
        const uint64_t t = server_now > back ? server_now - back : 0;
        MotionSample s;
        const Extra* x = nullptr;
        if (!track_.at(t, s, &x, nullptr)) return false;
        const bool jumped = s.t_us != played_us_ && (s.flags & kFlagTeleport);
        played_us_ = s.t_us;
        Vec3 at = s.pos + cfg_.offset, vel = s.vel;
        float heading = s.heading;
        Meta meta;
        meta.model = x->meta.model;
        Detail detail = x->detail;
        detail.ped2 = static_cast<uint8_t>(detail.ped2 & ~kPedAway); // the server's to say
        uint8_t flags = 0;
        const bool dead = (s.flags & kFlagDead) || core.dead();
        const bool in_car = !dead && (s.flags & kFlagVehicle) && x->meta.model2;
        watch_left_car(local_now_us, core);
        Mode want = in_car ? (x->meta.seat ? Mode::Riding : Mode::Driving) : Mode::Foot;

        if (want == Mode::Foot && !dead && cfg_.take_cars && borrow(local_now_us, core, at)) {
            // It drives a car someone left: that path, not the recorded one.
            const float t_s = static_cast<float>(local_now_us - borrow_from_us_) * 1e-6f - 1.0f, d = cfg_.drive_s;
            const float speed = 4.0f;
            float along = 0, v = 0;
            if (t_s > 0 && t_s < d) { along = speed * t_s; v = speed; }
            else if (t_s >= d) { along = std::max(0.0f, speed * (2 * d - t_s)); v = along > 0 ? -speed : 0; }
            const Vec3 ahead{-std::sin(borrow_heading_), std::cos(borrow_heading_), 0}; // the game's heading: 0 looks along +Y
            at = borrow_pos_ + ahead * along; vel = ahead * v; heading = borrow_heading_;
            meta.model2 = car_model_; meta.car = claim_; meta.look = car_look_;
            detail = {};
            detail.known = kCarEngine; detail.on = kCarEngine;
            flags = kFlagVehicle;
            want = Mode::Borrowing;
        } else if (want == Mode::Driving) {
            if (cfg_.car_beside > 0) at = s.pos + Vec3{std::cos(heading), std::sin(heading), 0} * cfg_.car_beside;
            if (mode_ != Mode::Driving || orig_car_ != x->meta.car || car_model_ != x->meta.model2) board(local_now_us, core, x->meta, at);
            settle_claim(local_now_us, core);
            meta.model2 = car_model_; meta.car = claim_; meta.look = x->meta.look;
            car_look_ = x->meta.look; car_detail_ = detail;
            flags = kFlagVehicle;
        } else if (want == Mode::Riding) {
            // In the same car, where that is now (it is not driven twice), in the next free seat: the server sees to that.
            Vec3 where, v;
            float h = 0;
            uint64_t model = 0;
            bool here = find_car(core, x->meta.car, local_now_us, where, v, h, model);
            if (!here && has_left_ && x->meta.car == core.my_car()) { where = left_.pos; h = left_.heading; model = left_.model; here = true; } // the car this client left itself
            if (here && model == x->meta.model2) {
                at = where; vel = v; heading = h;
                meta.model2 = model; meta.car = x->meta.car; meta.seat = x->meta.seat;
                flags = kFlagVehicle;
                if (mode_ != Mode::Riding) { n_.rides++; tell("rides in car %u, seat %u", x->meta.car, static_cast<unsigned>(x->meta.seat)); }
            } else {
                if (mode_ == Mode::Riding) tell("the car %u it rode in is not here any more", x->meta.car);
                detail.known = detail.on = detail.open = 0;
                want = Mode::Foot;
            }
        }
        if (want == Mode::Foot) { detail.known = detail.on = detail.open = 0; detail.tilt_pitch = detail.tilt_roll = 0; detail.steer = 0; }
        if (flags & kFlagVehicle) {
            if (want != Mode::Riding) { car_pos_ = at; car_heading_ = heading; }
        } else if (mode_ == Mode::Driving || mode_ == Mode::Borrowing) leave(core);
        const bool leap = !placed_ || jumped || (at - pos_).length2() > 25.0f;
        if (leap) { flags |= kFlagTeleport; if (placed_) n_.jumps++; }
        if (dead) { flags = static_cast<uint8_t>((flags & kFlagTeleport) | (s.flags & kFlagDead)); detail = {}; }
        if (want != mode_) mode_ = want;
        pos_ = at; placed_ = true;
        core.send_state(local_now_us, at, vel, heading, flags, meta, detail);
        list_left_car(local_now_us, core);
        return true;
    }

private:
    struct Extra {
        Meta meta;
        Detail detail;
        bool operator==(const Extra&) const = default;
    };
    template <class... A> void tell(const char* fmt, A... a) {
        if (!say) return;
        char b[200];
        std::snprintf(b, sizeof b, fmt, a...);
        say(b);
    }
    // Into a car. The one this client left near here, if it is that model: its own again. Else
    // another that stands here is taken only with take_cars. Else one of its own making, which
    // gets an id from the server.
    void board(uint64_t now, ClientCore& core, const Meta& m, Vec3 at) {
        n_.boarded++;
        orig_car_ = m.car; car_model_ = m.model2; car_look_ = m.look;
        claim_ = kNoLink;
        if (has_left_ && left_.model == m.model2 && (left_.pos - at).length2() < 15.0f * 15.0f && core.my_car() != kNoLink) claim_ = core.my_car();
        else if (cfg_.take_cars) claim_ = standing(core, at, 8.0f, m.model2);
        claimed_us_ = now;
        has_left_ = false;
        if (claim_ != kNoLink) n_.claims++;
        tell(claim_ == kNoLink ? "gets into a car of its own (like car %u)" : "gets into car %u", claim_ == kNoLink ? m.car : claim_);
    }
    void settle_claim(uint64_t now, ClientCore& core) {
        if (claim_ == kNoLink || !claimed_us_) return;
        if (core.my_car() == claim_) { n_.given++; claimed_us_ = 0; tell("the server gave it car %u", claim_); }
        else if (now - claimed_us_ > 1'500'000) { n_.refused++; tell("the server did not give it car %u: it drives one of its own", claim_); claim_ = kNoLink; claimed_us_ = 0; }
    }
    // A car that stands here and nobody drives: the nearest within `reach`, of `model` (0: any).
    uint16_t standing(const ClientCore& core, Vec3 at, float reach, uint64_t model) const {
        uint16_t best = kNoLink;
        float d2 = reach * reach;
        for (uint16_t id : core.live()) {
            const Replica& r = core.replicas()[id];
            if (!is_entity(id) || !r.has_meta || !is_parked(r.meta) || r.meta.kind != Kind::Vehicle || (model && r.meta.model != model) || (r.detail.on & kCarWrecked)) continue;
            const float d = (r.sample.pos - at).length2();
            if (d < d2) { d2 = d; best = id; }
        }
        return best;
    }
    // Where car `id` is: at the player who drives it, or standing.
    static bool find_car(const ClientCore& core, uint16_t id, uint64_t now, Vec3& at, Vec3& vel, float& heading, uint64_t& model) {
        if (!is_entity(id)) return false;
        const Replica* r = nullptr;
        if (core.replicas()[id].valid && core.replicas()[id].has_meta) { r = &core.replicas()[id]; model = r->meta.model; }
        else for (uint16_t p : core.live()) {
            const Replica& o = core.replicas()[p];
            if (!is_entity(p) && o.has_meta && (o.sample.flags & kFlagVehicle) && o.meta.car == id && o.meta.seat == 0) { r = &o; model = o.meta.model2; break; }
        }
        if (!r) return false;
        at = core.render_pos(*r, now); vel = r->sample.vel; heading = core.render_heading(*r, now);
        return true;
    }
    bool borrow(uint64_t now, ClientCore& core, Vec3 at) {
        if (borrow_from_us_) {
            if (claim_ != kNoLink && claimed_us_ && core.my_car() == claim_) { n_.given++; claimed_us_ = 0; borrow_from_us_ = now; tell("the server gave it car %u", claim_); }
            const bool refused = claimed_us_ && now - claimed_us_ > 1'500'000;
            if (refused) { n_.refused++; tell("the server did not give it car %u", claim_); claim_ = kNoLink; claimed_us_ = 0; }
            const bool done = !claimed_us_ && static_cast<float>(now - borrow_from_us_) * 1e-6f > 2 * cfg_.drive_s + 2.0f;
            if (refused || done) { borrow_from_us_ = 0; next_borrow_us_ = now + 10'000'000; return false; }
            if (claimed_us_) borrow_from_us_ = now; // it sits in it until the server has answered
            return true;
        }
        if (now < next_borrow_us_) return false;
        const uint16_t id = standing(core, at, 10.0f, 0);
        if (id == kNoLink) { seen_car_ = kNoLink; return false; }
        if (id != seen_car_) { seen_car_ = id; seen_car_us_ = now; }
        if (now - seen_car_us_ < 2'000'000) return false; // it has stood there a moment: nobody is about to drive off in it
        const Replica& r = core.replicas()[id];
        claim_ = id; claimed_us_ = now; borrow_from_us_ = now; n_.claims++;
        borrow_pos_ = r.sample.pos; borrow_heading_ = r.sample.heading; car_model_ = r.meta.model; car_look_ = r.meta.look; car_detail_ = {};
        has_left_ = false; seen_car_ = kNoLink;
        tell("takes car %u, which someone left", id);
        return true;
    }
    void leave(ClientCore& core) {
        n_.left++;
        has_left_ = true; listed_ = false; left_us_ = 0;
        left_ = OwnedEntity{};
        left_.k = static_cast<uint8_t>(kParkedK); left_.gen = ++left_gen_ & 15; left_.kind = Kind::Vehicle;
        left_.model = car_model_; left_.pos = car_pos_; left_.heading = car_heading_; left_.look = car_look_;
        left_.detail.known = static_cast<uint8_t>(car_detail_.known & (kCarEngine | kCarLights | kCarDoors));
        left_.detail.on = static_cast<uint8_t>(car_detail_.on & kCarLights);
        left_.detail.open = (left_.detail.known & kCarDoors) ? car_detail_.open : uint8_t{0};
        left_.has_detail = left_.detail.known != 0;
        claim_ = kNoLink; claimed_us_ = 0; orig_car_ = kNoLink;
        tell("gets out and leaves car %u", core.my_car());
    }
    void watch_left_car(uint64_t now, const ClientCore& core) {
        if (!has_left_) return;
        if (!left_us_) left_us_ = now;
        if (core.my_car() != kNoLink) { if (now - left_us_ > 500'000) listed_ = true; return; }
        if (!listed_) return;
        n_.lost++; has_left_ = false; listed_ = false; // the server says it is not this client's any more
        tell("someone else has the car it left%s", "");
    }
    void list_left_car(uint64_t now, ClientCore& core) {
        if (!has_left_ || now < next_list_us_) return;
        next_list_us_ = now + 100'000;
        core.send_entities(now, &left_, 1);
    }

    ReplayConfig cfg_;
    Track<Extra> track_;
    Mode mode_ = Mode::Waiting;
    Counts n_;
    Vec3 pos_, car_pos_, borrow_pos_;
    float car_heading_ = 0, borrow_heading_ = 0;
    bool placed_ = false, has_left_ = false, listed_ = false;
    uint64_t played_us_ = 0, claimed_us_ = 0, left_us_ = 0, next_list_us_ = 0, borrow_from_us_ = 0, next_borrow_us_ = 0, seen_car_us_ = 0;
    uint64_t car_model_ = 0;
    uint16_t orig_car_ = kNoLink, claim_ = kNoLink, seen_car_ = kNoLink;
    VehicleLook car_look_;
    Detail car_detail_;
    OwnedEntity left_;
    uint8_t left_gen_ = 0;
};

} // namespace mp
