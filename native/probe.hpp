// probe=1 in vicemp.ini: one minute of measuring, in the game, what no test outside it can say:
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
    int phase = 0; // 0 waits for its moment, 1 its ped is being made, 2 a step, 3 done
    uint64_t since_us = 0, last_us = 0;
    size_t step = 0;
    bool begun = false;
    SpawnTask task;
    uint64_t model = 0;
    Puppet pu;
    mp::Vec3 start, dir, was, from;
    float lane = 0, path = 0, off_sum = 0, off_worst = 0, jump_worst = 0, best = 0;
    int n = 0, walking = 0, running = 0, sprinting = 0;
} g_probe;
bool is_probe(Entity e) { return g_probe.pu.body.valid() && e == g_probe.pu.body; }
void delete_probe() { delete_entity(g_probe.pu.body); if (g_probe.phase) g_probe.phase = 3; }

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

void probe_frame(Entity me, mp::Vec3 here, uint64_t now) {
    Probe& p = g_probe;
    if (p.phase == 3) return;
    if (p.phase == 0) {
        const bool ready = !native::IS_PED_IN_ANY_VEHICLE(me) && (here - p.was).length2() < 0.01f;
        p.was = here;
        if (!ready || !p.since_us) { p.since_us = now; return; }
        if (now - p.since_us < 6'000'000 || g_spawning != -1) return;
        probe_rays(me, here, now);
        p.lane = std::clamp(p.best - 3.0f, 0.0f, 16.0f);
        if (p.lane < 5.0f) { log("probe: no 8 m of open ground here (%.1f m): stand somewhere open", p.best); p.since_us = now; return; }
        p.start = here + p.dir * 1.5f;
        p.model = native::GET_ENTITY_MODEL(me);
        native::REQUEST_MODEL(p.model);
        if (!spawn_ped_begin(p.model, v3(p.start), heading_along(p.dir.x, p.dir.y), p.task)) { log("probe: the game made no ped"); p.phase = 3; return; }
        log("probe: a ped walks %.1f m and back, in front of you, for about a minute: leave it room", p.lane);
        p.phase = 1; p.since_us = now;
        return;
    }
    if (p.phase == 1) {
        g_spawn_retry_us = now + 500'000; // one creation at a time
        Entity e;
        const int st = spawn_poll(p.task, e);
        if (st == 0) return;
        if (st < 0) { log("probe: the game made no ped"); p.phase = 3; return; }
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
    if (p.step >= std::size(kProbe)) { log("probe: done"); delete_entity(p.pu.body); p.phase = 3; return; }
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
        drive_on_foot(p.pu, r, at, heading_along(v.x, v.y), now, true);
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
