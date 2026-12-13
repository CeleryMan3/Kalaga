// probe=1 in vicemp.ini: two minutes of measuring, in the game, what no test outside it can say:
// how fast a ped of ours walks for what it is told, how closely it keeps to a place that moves
// (walking as other players' do), and what a ray through the world says. Every
// line goes to vicemp.log as "probe: ...". It needs the player on foot, in the open, standing
// still; it is done once, then nothing. Included by plugin.cpp: it uses the plugin's own code.
#pragma once

struct ProbeStep {
    const char* name;
    int how;        // 0: told a gait, nothing else; 1: kept to a moving place, as another player's is
    float a, b;     // 0: the gait; 1: the place's speed, and the radius of its circle (0: along a line and back)
    float seconds;
};
constexpr ProbeStep kProbe[] = {
    {"walk", 0, 1.0f, 0, 2.8f}, {"run", 0, 2.0f, 0, 2.8f}, {"sprint", 0, 3.0f, 0, 2.8f},
    {"at 1.5 m/s", 1, 1.5f, 0, 4}, {"at 4.5 m/s", 1, 4.5f, 0, 4}, {"at 6.5 m/s", 1, 6.5f, 0, 4}, {"in a circle at 1.5 m/s", 1, 1.5f, 2.5f, 4}, {"in a circle at 4 m/s", 1, 4.0f, 4.0f, 4},
};
struct Probe {
    int phase = 0; // 0 waits for its moment, 1 its ped is being made, 2 a step, 3 done, 4 a car is being made, 5 a step with the car
    uint64_t since_us = 0, last_us = 0;
    size_t step = 0;
    bool begun = false;
    Entity made;       // what has come out of a creation (Making::id kForProbe), not looked at yet
    uint64_t model = 0;
    Puppet pu, car; // its ped; its car (as the body of a street car)
    mp::Replica shown; // what the car is told to look like
    mp::Vec3 start, dir, was, from;
    float lane = 0, path = 0, off_sum = 0, off_worst = 0, jump_worst = 0, best = 0;
    int n = 0, walking = 0, running = 0, sprinting = 0;
} g_probe;
bool is_probe(Entity e) { return (g_probe.made.valid() && e == g_probe.made) || (g_probe.pu.body.valid() && e == g_probe.pu.body) || (g_probe.car.body.valid() && e == g_probe.car.body); }
void probe_gets(Entity e) { g_probe.made = e; }
void delete_probe() { unwant(kForProbe); delete_entity(g_probe.made); delete_entity(g_probe.pu.body); delete_entity(g_probe.car.body); if (g_probe.phase) g_probe.phase = 3; }

// The world around the player: what a ray hits first with several sets of flags, against what
// the line of sight says, and what each costs. Returns the longest clear way, for the lane.
void probe_rays(Entity me, mp::Vec3 here, uint64_t) {
    Probe& p = g_probe;
    LARGE_INTEGER f, t0, t1;
    QueryPerformanceFrequency(&f);
    p.best = 0;
    for (int i = 0; i < 16; ++i) {
        const float b = static_cast<float>(i) * (kPi / 8.0f);
        const mp::Vec3 d{-std::sin(b), std::cos(b), 0};
        float dist[4] = {-1, -1, -1, -1};
        constexpr int flags[4] = {1, 17, 273, -1};
        float us = 0;
        if (g_can.ray)
            for (int k = 0; k < 4; ++k) {
                bool hit = false;
                Vector3 at{};
                const mp::Vec3 a = here + mp::Vec3{0, 0, 0.4f}, z = a + d * 60.0f;
                QueryPerformanceCounter(&t0);
                const bool ok = native::RAY(v3(a), v3(z), flags[k], me, hit, at);
                QueryPerformanceCounter(&t1);
                us = static_cast<float>(t1.QuadPart - t0.QuadPart) * 1e6f / static_cast<float>(f.QuadPart);
                if (ok) dist[k] = hit ? (vec(at) - a).length() : 60.0f;
            }
        QueryPerformanceCounter(&t0);
        const float sight = sight_reach(me, here + mp::Vec3{0, 0, 0.4f}, d);
        QueryPerformanceCounter(&t1);
        log("probe: ray %2d: map %.1f m, map+things %.1f, +plants %.1f, everything %.1f (%.0f us each); line of sight %.1f m (%.0f us)", i, dist[0], dist[1], dist[2], dist[3], us, sight,
            static_cast<float>(t1.QuadPart - t0.QuadPart) * 1e6f / static_cast<float>(f.QuadPart));
        float low = dist[3];
        bool hit = false;
        Vector3 at{};
        const mp::Vec3 a = here - mp::Vec3{0, 0, 0.5f};
        if (g_can.ray && native::RAY(v3(a), v3(a + d * 30.0f), -1, me, hit, at)) low = std::min(low < 0 ? 30.0f : low, hit ? (vec(at) - a).length() : 30.0f);
        if (low > p.best) { p.best = low; p.dir = d; }
    }
    bool hit = false;
    Vector3 at{};
    if (g_can.ray) {
        bool ok = native::RAY(v3(here), v3(here - mp::Vec3{0, 0, 5}), 1, me, hit, at);
        log("probe: straight down: %s, %.2f m to the ground", !ok ? "no answer" : hit ? "hit" : "nothing", hit ? here.z - at.z : 0.0f);
        ok = native::RAY(v3(here), v3(here + mp::Vec3{0, 0, 60}), 1, me, hit, at);
        log("probe: straight up: %s", !ok ? "no answer" : hit ? "something overhead" : "open sky");
    }
}

// Where the thing to follow is after `t` seconds of this step, and how it moves.
void probe_place(const ProbeStep& s, float t, mp::Vec3& at, mp::Vec3& v) {
    const Probe& p = g_probe;
    if (s.b > 0) { // a circle beside the start
        const float w = s.a / s.b, side = std::atan2(p.dir.y, p.dir.x) - kPi * 0.5f;
        const mp::Vec3 mid = p.start + mp::Vec3{-std::cos(side), -std::sin(side), 0} * s.b;
        at = mid + mp::Vec3{std::cos(side + w * t), std::sin(side + w * t), 0} * s.b;
        v = mp::Vec3{-std::sin(side + w * t), std::cos(side + w * t), 0} * s.a;
        return;
    }
    float gone = std::fmod(s.a * t, p.lane * 2.0f);
    const bool back = gone > p.lane;
    if (back) gone = p.lane * 2.0f - gone;
    at = p.start + p.dir * gone;
    v = p.dir * (back ? -s.a : s.a);
}

// The same for a car: how closely it keeps to a place that moves, a ped getting in and out of
// it, and whether what it is told to look like is what the game then says it looks like.
struct CarStep { const char* name; int how; float a, b, seconds; }; // how 0: kept to a moving place (its speed, its circle); 1: the ped gets in; 2: out; 3: put in as a passenger; 4: kCarLooks[a]; 5: one value set on a whole car, then read for a while (a: 0 body, 1 engine, 2 door; b: to what, or which door)
struct CarLook {
    const char* name;
    void (*ask)(mp::Replica&);
    bool (*is)(const mp::Detail&, const mp::VehicleLook&);
};
const CarLook kCarLooks[] = {
    {"engine on", [](mp::Replica& r) { r.detail.on |= mp::kCarEngine; }, [](const mp::Detail& d, const mp::VehicleLook&) { return (d.on & mp::kCarEngine) != 0; }},
    {"headlights on", [](mp::Replica& r) { r.detail.on |= mp::kCarLights; }, [](const mp::Detail& d, const mp::VehicleLook&) { return (d.on & mp::kCarLights) != 0; }},
    {"headlights off", [](mp::Replica& r) { r.detail.on &= static_cast<uint8_t>(~mp::kCarLights); }, [](const mp::Detail& d, const mp::VehicleLook&) { return !(d.on & mp::kCarLights); }},
    {"front doors open", [](mp::Replica& r) { r.detail.open |= 3; }, [](const mp::Detail& d, const mp::VehicleLook&) { return (d.open & 3) == 3; }},
    {"front doors shut", [](mp::Replica& r) { r.detail.open &= static_cast<uint8_t>(~3); }, [](const mp::Detail& d, const mp::VehicleLook&) { return !(d.open & 3); }},
    {"body at 60%", [](mp::Replica& r) { r.meta.look.health = 600; }, [](const mp::Detail&, const mp::VehicleLook& l) { return l.health >= 580 && l.health <= 620; }},
    {"engine at 50%", [](mp::Replica& r) { r.meta.look.engine = 500; }, [](const mp::Detail&, const mp::VehicleLook& l) { return l.engine >= 480 && l.engine <= 520; }},
    {"a window out", [](mp::Replica& r) { r.meta.look.windows |= 1; }, [](const mp::Detail&, const mp::VehicleLook& l) { return (l.windows & 1) != 0; }},
    {"a tyre burst", [](mp::Replica& r) { r.meta.look.tyres |= 1; }, [](const mp::Detail&, const mp::VehicleLook& l) { return (l.tyres & 1) != 0; }},
    {"a door torn off", [](mp::Replica& r) { r.meta.look.broken |= 1; }, [](const mp::Detail&, const mp::VehicleLook& l) { return (l.broken & 1) != 0; }},
    {"all repaired", [](mp::Replica& r) { r.meta.look.broken = r.meta.look.tyres = r.meta.look.windows = 0; r.meta.look.health = r.meta.look.engine = 1000; },
     [](const mp::Detail&, const mp::VehicleLook& l) { return !l.broken && !l.tyres && !l.windows && l.health >= 980 && l.engine >= 980; }},
    {"a wreck", [](mp::Replica& r) { r.detail.known |= mp::kCarWrecked; r.detail.on |= mp::kCarWrecked; }, [](const mp::Detail& d, const mp::VehicleLook& l) { return (d.on & mp::kCarWrecked) || (l.health == 0 && l.engine == 0 && !(d.on & mp::kCarEngine)); }},
};
constexpr CarStep kCarSteps[] = {
    {"at 4 m/s", 0, 4, 0, 5}, {"at 10 m/s", 0, 10, 0, 5}, {"in a circle at 4 m/s", 0, 4, 6, 6},
    {"", 1, 0, 0, 7}, {"", 2, 0, 0, 5}, {"", 3, 0, 0, 2}, {"", 2, 0, 0, 5},
    {"", 4, 0, 0, 1.5f}, {"", 4, 1, 0, 1.5f}, {"", 4, 2, 0, 1.5f}, {"", 4, 3, 0, 2}, {"", 4, 4, 0, 2}, {"", 4, 5, 0, 1.5f}, {"", 4, 6, 0, 1.5f}, {"", 4, 7, 0, 1.5f}, {"", 4, 8, 0, 1.5f},
    {"", 4, 9, 0, 1.5f}, {"", 4, 10, 0, 2},
    {"body", 5, 0, 0.9f, 3}, {"body", 5, 0, 0.6f, 3}, {"body", 5, 0, 0.3f, 3},
    {"engine", 5, 1, 0.9f, 4}, {"engine", 5, 1, 0.7f, 4}, {"engine", 5, 1, 0.5f, 4}, {"engine", 5, 1, 0.3f, 4}, {"engine", 5, 1, 0.1f, 4},
    {"door", 5, 2, 0, 3}, {"door", 5, 2, 1, 3}, {"door", 5, 2, 2, 3}, {"door", 5, 2, 3, 3}, {"door", 5, 2, 4, 3}, {"door", 5, 2, 5, 3},
    {"", 4, 11, 0, 2},
};
void probe_car(Entity me, uint64_t now) {
    Probe& p = g_probe;
    const auto over = [&](const char* why) { log("probe: %s", why); delete_probe(); };
    const float way = heading_along(p.dir.x, p.dir.y);
    if (p.phase == 2) { // its walking is done: a car like one that is about
        Entity found[8];
        const int n = nearby(native::kNearbyVehicles, me, found, 8);
        uint64_t model = 0;
        for (int i = 0; i < n && !model; ++i) if (found[i].valid() && native::DOES_ENTITY_EXIST(found[i]) && !is_ours(found[i])) model = native::GET_ENTITY_MODEL(found[i]);
        if (!model) { if (now - p.since_us > 30'000'000) over("no car about to make another like it: done without one"); return; }
        if (!model_ready(model, now)) return;
        if (making_any()) return;
        if (!begin_for_probe(true, model, p.start + mp::Vec3{0, 0, 0.3f}, way)) return over("the game made no car: done");
        native::SET_ENTITY_COORDS_NO_OFFSET(p.pu.body, v3(p.start - p.dir * 3.0f));
        p.phase = 4; p.since_us = now;
        return;
    }
    if (p.phase == 4) {
        g_spawn_retry_us = now + 500'000;
        if (making(kForProbe)) return;
        const Entity e = std::exchange(p.made, Entity{});
        if (!e.valid()) return over("the game made no car: done");
        native::SET_ENTITY_AS_MISSION_ENTITY(e);
        log("probe: a car, as it is made: the game says it is %s; seats %d", !g_can.visible ? "(cannot tell)" : native::IS_ENTITY_VISIBLE(e) ? "drawn" : "not drawn", g_can.passengers ? native::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(e) + 1 : -1);
        if (g_can.visible) native::SET_ENTITY_VISIBLE(e, true);
        native::SET_VEHICLE_ENGINE_ON(e);
        p.car = Puppet{}; p.car.body = e;
        p.phase = 5; p.step = 0; p.since_us = 0;
        return;
    }
    const Entity car = p.car.body;
    if (!native::DOES_ENTITY_EXIST(car) || !native::DOES_ENTITY_EXIST(p.pu.body)) return over("its car or its ped is gone: done");
    if (p.step >= std::size(kCarSteps)) return over("done");
    const CarStep& s = kCarSteps[p.step];
    if (!p.since_us) {
        p.since_us = p.last_us = now; p.begun = false;
        p.path = p.off_sum = p.off_worst = p.jump_worst = 0; p.n = 0;
        if (s.how == 0) {
            native::SET_ENTITY_COORDS_NO_OFFSET(car, v3(p.start + mp::Vec3{0, 0, 0.3f})); native::SET_ENTITY_HEADING(car, way);
            native::SET_ENTITY_COORDS_NO_OFFSET(p.pu.body, v3(p.start - p.dir * 4.0f));
        } else if (s.how == 1) { // beside the driver's door
            native::SET_ENTITY_VELOCITY(car, {});
            const mp::Vec3 at = vec(native::GET_ENTITY_COORDS(car)), f = vec(native::GET_ENTITY_FORWARD_VECTOR(car));
            native::CLEAR_PED_TASKS(p.pu.body);
            native::SET_ENTITY_COORDS_NO_OFFSET(p.pu.body, v3(at + mp::Vec3{-f.y * 3.5f, f.x * 3.5f, 0.3f}));
        }
        return;
    }
    if (now - p.since_us < 700'000) return;
    const float t = static_cast<float>(now - p.since_us - 700'000) * 1e-6f;
    if (s.how == 0) {
        const mp::Vec3 have = vec(native::GET_ENTITY_COORDS(car));
        ProbeStep as{s.name, 1, s.a, s.b, s.seconds};
        mp::Replica r;
        mp::Vec3 at;
        probe_place(as, t, at, r.sample.vel);
        at.z = have.z;
        if (t > 1.0f) {
            const float dx = at.x - have.x, dy = at.y - have.y, off = std::sqrt(dx * dx + dy * dy);
            p.off_sum += off; p.off_worst = std::max(p.off_worst, off);
            if (p.n++) p.path += (have - p.was).length();
        }
        p.was = have;
        place_vehicle(car, r, at, heading_along(r.sample.vel.x, r.sample.vel.y), true, &p.car);
        if (t < s.seconds) return;
        if (p.n > 1) log("probe: a car kept to a place %s: off by %.2f m on average, %.2f at worst; moved %.2f m/s (%d frames)", s.name, p.off_sum / static_cast<float>(p.n), p.off_worst, p.path / (t - 1.0f), p.n);
    } else if (s.how == 4) {
        const CarLook& l = kCarLooks[static_cast<size_t>(s.a)];
        mp::Detail d;
        mp::VehicleLook look;
        if (!p.begun) {
            p.begun = true;
            if (s.a == 0) { // from what it is
                read_vehicle(car, {}, d, look);
                p.shown = {}; p.shown.detail = d; p.shown.meta.look = look;
                p.shown.detail.known &= static_cast<decltype(d.known)>(~mp::kCarHorn);
                log("probe: the car says: known %02x on %02x open %02x; body %u engine %u of 1000", d.known, d.on, d.open, look.health, look.engine);
            }
            l.ask(p.shown);
        }
        apply_vehicle(p.car, car, p.shown, now);
        if (t < s.seconds) return;
        read_vehicle(car, {}, d, look);
        log("probe: a car told: %s: %s (on %02x open %02x; body %u engine %u; broken %02x tyres %02x windows %02x)", l.name, l.is(d, look) ? "so it is" : "NOT SO", d.on, d.open, look.health, look.engine, look.broken, look.tyres, look.windows);
    } else if (s.how == 5) {
        static char line[400];
        static int at, next;
        static constexpr float kWhen[] = {0.0f, 0.1f, 0.3f, 0.8f, 1.5f, 2.5f, 3.9f};
        const int door = static_cast<int>(s.b);
        const auto read = [&] {
            if (s.a == 2) at += snprintf(line + at, sizeof line - at, " %.1fs %.2f%s", t, native::DOOR_OPEN_RATIO(car, door), native::DOOR_BROKEN(car, door) ? " (off)" : "");
            else at += snprintf(line + at, sizeof line - at, " %.1fs body %.2f engine %.2f%s", t, native::BODY_HEALTH(car), native::VEHICLE_ENGINE_HEALTH(car), native::IS_ENTITY_ON_FIRE(car) ? " on fire" : "");
            at = std::min(at, static_cast<int>(sizeof line) - 1);
        };
        if (!p.begun) {
            p.begun = true; at = 0; next = 1; line[0] = 0;
            if (s.a == 2 && !native::HAS_DOOR(car, door)) { log("probe: door %d: this car has none", door); ++p.step; p.since_us = 0; return; }
            if (s.a != 2) native::REPAIR_VEHICLE(car);
            read();
            if (s.a == 0) native::SET_BODY_HEALTH(car, s.b);
            else if (s.a == 1) native::SET_VEHICLE_ENGINE_HEALTH(car, s.b);
            else native::OPEN_DOOR(car, door);
            at += snprintf(line + at, sizeof line - at, " | set:");
            read();
            return;
        }
        if (next < static_cast<int>(std::size(kWhen)) && t >= kWhen[next]) { while (next < static_cast<int>(std::size(kWhen)) && t >= kWhen[next]) ++next; read(); }
        if (t < s.seconds) return;
        log("probe: %s %.1f:%s", s.name, s.b, line);
        if (s.a == 2) native::SHUT_DOOR(car, door); else native::REPAIR_VEHICLE(car);
    } else {
        const bool in = native::IS_PED_IN_ANY_VEHICLE(p.pu.body) && native::GET_VEHICLE_PED_IS_USING(p.pu.body) == car;
        if (!p.begun) {
            p.begun = true;
            if (s.how == 1) native::TASK_ENTER_VEHICLE(p.pu.body, car, 6000, -1, 2.0f);
            else if (s.how == 2) native::TASK_LEAVE_VEHICLE(p.pu.body, car);
            else native::SET_PED_INTO_VEHICLE(p.pu.body, car, 0);
            return;
        }
        const bool there = s.how == 2 ? !in : in;
        if (!there && t < s.seconds) return;
        const int seat = in ? native::GET_SEAT_PED_IS_USING(p.pu.body) : -9;
        if (there && s.how != 2 && t < 0.5f) return; // (its seat is read a moment later)
        log("probe: its ped %s: %s after %.1f s (seat %d)", s.how == 1 ? "walks to the car and gets in" : s.how == 2 ? "gets out" : "is put in as a passenger", there ? "done" : "NOT DONE", t, seat);
        if (s.how == 2 && !there) { native::CLEAR_PED_TASKS(p.pu.body); const mp::Vec3 at = vec(native::GET_ENTITY_COORDS(car)); native::SET_ENTITY_COORDS_NO_OFFSET(p.pu.body, v3(at + mp::Vec3{3, 0, 0.5f})); }
    }
    ++p.step; p.since_us = 0;
}

void probe_frame(Entity me, mp::Vec3 here, uint64_t now) {
    Probe& p = g_probe;
    if (p.phase == 3) return;
    if (p.phase >= 4) { probe_car(me, now); return; }
    if (p.phase == 0) {
        const bool ready = !native::IS_PED_IN_ANY_VEHICLE(me) && (here - p.was).length2() < 0.01f;
        p.was = here;
        if (!ready || !p.since_us) { p.since_us = now; return; }
        if (now - p.since_us < 6'000'000 || making_any()) return;
        probe_rays(me, here, now);
        p.lane = std::clamp(p.best - 3.0f, 0.0f, 16.0f);
        if (p.lane < 5.0f) { log("probe: no 8 m of open ground here (%.1f m): stand somewhere open", p.best); p.since_us = now; return; }
        p.start = here + p.dir * 1.5f;
        p.model = native::GET_ENTITY_MODEL(me);
        native::REQUEST_MODEL(p.model);
        if (!begin_for_probe(false, p.model, p.start, heading_along(p.dir.x, p.dir.y))) { log("probe: the game made no ped"); p.phase = 3; return; }
        log("probe: a ped walks %.1f m and back, in front of you, for half a minute, then a car drives there: leave them room", p.lane);
        p.phase = 1; p.since_us = now;
        return;
    }
    if (p.phase == 1) {
        g_spawn_retry_us = now + 500'000; // one creation at a time
        if (making(kForProbe)) return;
        const Entity e = std::exchange(p.made, Entity{});
        if (!e.valid()) { log("probe: the game made no ped"); p.phase = 3; return; }
        native::SET_ENTITY_AS_MISSION_ENTITY(e);
        native::SET_ENTITY_INVINCIBLE(e, 1);
        log("probe: as it is made, the game says it is %s", !g_can.visible ? "(cannot tell)" : native::IS_ENTITY_VISIBLE(e) ? "drawn" : "not drawn");
        if (g_can.visible) native::SET_ENTITY_VISIBLE(e, true);
        native::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(e, 1);
        native::SET_PED_KEEP_TASK(e, 1);
        p.pu = Puppet{}; p.pu.body = e;
        p.phase = 2; p.since_us = 0;
        return;
    }
    if (!native::DOES_ENTITY_EXIST(p.pu.body)) { log("probe: its ped is gone"); p.pu.body = {}; p.phase = 3; return; }
    if (p.step >= std::size(kProbe)) { if (!p.since_us) p.since_us = now; probe_car(me, now); return; }
    const ProbeStep& s = kProbe[p.step];
    const float way = heading_along(p.dir.x, p.dir.y);
    if (!p.since_us) { // back to the start, and still for a moment
        native::CLEAR_PED_TASKS(p.pu.body);
        native::SET_ENTITY_COORDS_NO_OFFSET(p.pu.body, v3(p.start));
        native::SET_ENTITY_HEADING(p.pu.body, way);
        const Entity body = p.pu.body;
        p.pu = Puppet{}; p.pu.body = body;
        p.since_us = p.last_us = now; p.begun = false;
        p.path = p.off_sum = p.off_worst = p.jump_worst = 0; p.n = p.walking = p.running = p.sprinting = 0;
        return;
    }
    if (now - p.since_us < 400'000) return;
    const float t = static_cast<float>(now - p.since_us - 400'000) * 1e-6f, dt = static_cast<float>(now - p.last_us) * 1e-6f;
    p.last_us = now;
    const mp::Vec3 have = vec(native::GET_ENTITY_COORDS(p.pu.body));
    const bool counts = t > 0.9f; // it has got going
    if (counts && p.n) { const float moved = (have - p.was).length(); p.path += moved; p.jump_worst = std::max(p.jump_worst, moved - 8.0f * dt); }
    if (counts && !p.n) { p.from = have; }
    p.was = have;
    if (s.how == 0) {
        if (!p.begun) {
            p.begun = true;
            native::GoStraight g{};
            const mp::Vec3 to = p.start + p.dir * 60.0f;
            g.x = to.x; g.y = to.y; g.z = to.z; g.blend = s.a; g.timeout_ms = 20000; g.heading = way;
            native::TASK_GO_STRAIGHT_TO_COORD(p.pu.body, g);
        }
    } else {
        mp::Vec3 at, v;
        probe_place(s, t, at, v);
        if (counts) { const float dx = at.x - have.x, dy = at.y - have.y, off = std::sqrt(dx * dx + dy * dy); p.off_sum += off; p.off_worst = std::max(p.off_worst, off); }
        mp::Replica r;
        r.sample.vel = v;
        at.z = have.z; // (the ground is the game's)
        drive_on_foot(p.pu, r, at, v, heading_along(v.x, v.y), now);
    }
    if (counts) {
        ++p.n;
        if (g_can.gait) {
            if (native::PED_STATE(native::kPedSprinting, p.pu.body)) ++p.sprinting;
            else if (native::PED_STATE(native::kPedRunning, p.pu.body)) ++p.running;
            else if (native::PED_STATE(native::kPedWalking, p.pu.body)) ++p.walking;
        }
    }
    const bool out = s.how == 0 && (have - p.start).length() > p.lane;
    if (t < s.seconds && !out) return;
    if (p.n > 1) {
        const float secs = std::max(0.05f, t - 0.9f), pc = 100.0f / static_cast<float>(p.n);
        if (s.how == 0) log("probe: told %s: %.2f m/s (walks %.0f%%, runs %.0f%%, sprints %.0f%% of %d frames)", s.name, p.path / secs, p.walking * pc, p.running * pc, p.sprinting * pc, p.n);
        else log("probe: kept to a place %s: off by %.2f m on average, %.2f at worst; moved %.2f m/s, worst jump %.2f m (walks %.0f%%, runs %.0f%%, sprints %.0f%% of %d frames)", s.name,
                 p.off_sum / static_cast<float>(p.n), p.off_worst, p.path / secs, p.jump_worst, p.walking * pc, p.running * pc, p.sprinting * pc, p.n);
    } else log("probe: told %s: over in %.1f s, nothing measured", s.name, t);
    ++p.step; p.since_us = 0;
}
