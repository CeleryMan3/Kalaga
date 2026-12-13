// The plugin's own code (hook.cpp, plugin.cpp) run against a pretend game: natives of ours that
// answer, and that really fault when told to. No game, no hook: an .exe, run by selftest.sh
// under Wine. It tests what cannot be tried in the game on purpose: a fault in a native the
// plugin cannot do without, at the worst moment, and what is put back afterwards.
#include "hook.cpp"
#include "plugin.cpp"

#include <set>

namespace {

uint64_t g_fault_id = 0; // this native faults ...
int g_fault_times = 0;   // ... this many times more
std::vector<uint64_t> g_calls;
std::set<uint64_t> g_alive;  // entities the pretend game has
bool g_controls = true, g_weather = false, g_mission_flag = false, g_trains = true;
int64_t g_frame_no = 0;
float g_speed = 1.0f;       // the pretend game's speed
bool g_boom = false;        // something explodes where it is asked about
uint64_t g_thing = 0;       // what we have thrown
int g_bad = 0, g_tests = 0;
#define EXPECT(x) do { ++g_tests; if (!(x)) { ++g_bad; printf("  FAILED line %d: %s\n", __LINE__, #x); } } while (0)

template <uint64_t Id> void pretend(NativeContext* c) {
    g_calls.push_back(Id);
    if (g_fault_id == Id && g_fault_times > 0) { --g_fault_times; *reinterpret_cast<volatile int*>(8) = 1; }
    auto set = [&](uint64_t v) { c->ret[0] = v; };
    if constexpr (Id == kPlayerPedId) { c->ret[0] = 1; c->ret[1] = 1; }
    else if constexpr (Id == kGetFrameCount) set(static_cast<uint64_t>(g_frame_no));
    else if constexpr (Id == kThisThread) set(7);
    else if constexpr (Id == native::kEntityExists) set(g_alive.count(c->args[0]));
    else if constexpr (Id == native::kDeleteEntity || Id == 0x066C9A3A33F10EBFull) { auto* e = reinterpret_cast<Entity*>(c->args[0]); g_alive.erase(e->a); *e = {}; }
    else if constexpr (Id == 0x6C660BB25792A0F9ull) { const float p[4] = {100, 200, 30, 0}; memcpy(c->ret, p, 16); }
    else if constexpr (Id == 0xD225B15A307E896Eull) set(c->args[0] >= 100 && c->args[0] < 200); // a ped
    else if constexpr (Id == 0x158C3F087DC97878ull) set(200);
    else if constexpr (Id == native::kSetPlayerControl) g_controls = c->args[1] != 0;
    else if constexpr (Id == 0x01F6A4A5A6E8B0E5ull) g_weather = true;
    else if constexpr (Id == 0xECE1B51627A201A3ull) g_weather = false;
    else if constexpr (Id == 0xA57D0A7C46C570F5ull) g_mission_flag = c->args[0] != 0;
    else if constexpr (Id == native::kRandomTrains) g_trains = c->args[0] != 0;
    else if constexpr (Id == native::kSetTimeScale) memcpy(&g_speed, c->args, 4);
    else if constexpr (Id == native::kExplosionInSphere) set(g_boom);
    else if constexpr (Id == 0x45C31B9F8782A497ull) { c->ret[0] = g_thing; c->ret[1] = g_thing ? 1 : 0; } // GET_PROJECTILE_LAUNCHED_BY_PED
    else if constexpr (Id == 0x668E1BDBC2DA5019ull) set(1); // HAS_DOOR
}
template <uint64_t... Ids> void bind_all() { ((g_natives[Ids] = reinterpret_cast<void*>(&pretend<Ids>)), ...); }

// A script of the pretend game's asks for a speed, through the native as the game has it.
void script_speed(float f) {
    uint64_t in[1] = {}, ret[4] = {};
    memcpy(in, &f, 4);
    NativeContext c{in, ret, 1, 1};
    volatile Handler h = &pretend<native::kSetTimeScale>; // (the compiler must not call past the hook)
    h(&c);
}
int called(uint64_t id) { return static_cast<int>(std::count(g_calls.begin(), g_calls.end(), id)); }

void tick() {
    ++g_frame_no;
    uint64_t ret[4] = {};
    NativeContext c{nullptr, ret, 0, 2};
    hk_player_ped_id(&c);
}

int g_phase = 0;
void (*g_moment)() = nullptr;
void frame_under_test() {
    if (g_phase == 0) return;
    if (g_phase == 1) { on_frame(); return; }
    g_phase = 1;
    g_moment();
    on_frame();
}

// What a player is in the middle of when it happens: typing (the controls are taken), two other
// players shown, one in a car, the weather forced, a mission flag, trains off.
void busy() {
    probe_natives();
    g_typing = true;
    chat_focus(true);
    native::SET_WEATHER_TYPE_NOW_PERSIST(1); g_weather_forced = true;
    native::SET_MISSION_FLAG(1); g_mission_flag_set = true;
    native::SET_RANDOM(native::kRandomTrains, false); g_quiet = 1;
    for (uint64_t e : {101, 102, 201, 202}) g_alive.insert(e);
    Puppet& a = g_puppets[3]; a.body = {101, 1}; a.car = {201, 1}; a.car_model = 5; a.car_sid = 2000;
    Puppet& b = g_puppets[4]; b.body = {102, 1};
    g_loose[2001] = {{202, 1}, 5, 0};
}

int run(const std::string& what) {
    g_cfg = Settings{};
    g_cfg.enabled = true; g_cfg.restore_position = false;
    if (const char* at = getenv("VICEMP_SERVER")) g_cfg.server = at;
    if (what == "addresses") g_cfg.server = "localhost:30977";
    g_build = kKnownBuild;
    InitializeCriticalSection(&g_log_lock);
    g_dir = L".";
    g_log = _wfopen(L"selftest.log", L"a");
    log("--- %s", what.c_str());
    bind_all<
#include "selftest_ids.inc"
    >();
    g_orig_player_ped = &pretend<kPlayerPedId>; g_frame_count = &pretend<kGetFrameCount>; g_this_thread = &pretend<kThisThread>;
    WSADATA w; WSAStartup(MAKEWORD(2, 2), &w);
    g_on_frame = frame_under_test;
    g_alive = {1};
    set_off_handler(on_switched_off, after_switched_off);
    for (int i = 0; i < 70; ++i) tick();
    EXPECT(g_chosen == 7 && !switched_off());
    g_phase = 1;
    const bool online = getenv("VICEMP_SERVER") != nullptr;
    for (int i = 0; i < (online ? 400 : 5); ++i) { tick(); if (online) Sleep(10); if (online && g_core && g_core->connected() && i > 200) break; }
    if (online) EXPECT(g_core && g_core->connected());
    EXPECT(!switched_off());

    const auto one = [&](uint64_t id, int times) { // the fault happens while the line is being typed
        g_fault_id = id; g_fault_times = 0;
        static int n; n = times;
        g_moment = [] { busy(); EXPECT(!g_controls && g_weather && g_mission_flag && !g_trains); g_fault_times = n; uint64_t a[4] = {101, 1, 0, 0}; call(g_fault_id, a, 2); };
        g_phase = 2;
        tick();
        g_calls.clear();
    };
    const auto all_back = [&] {
        EXPECT(g_controls); EXPECT(!g_weather); EXPECT(!g_mission_flag); EXPECT(g_trains); EXPECT(!g_typing); EXPECT(g_puppets.empty() && g_loose.empty());
    };
    if (what == "core") { // any native the plugin stands on, chosen by VICEMP_CORE
        const uint64_t id = strtoull(getenv("VICEMP_CORE"), nullptr, 16);
        EXPECT(is_core(id));
        one(id, 1);
        EXPECT(switched_off());
        all_back();
        if (id != native::kDeleteEntity) EXPECT(g_alive == std::set<uint64_t>{1}); // nothing of ours is left in the game
        else EXPECT(!g_alive.count(101) && !g_alive.count(102));                    // the peds go another way; cars stay
        EXPECT(native_faults(id) == 1); // it was not asked again
        for (int i = 0; i < 5; ++i) tick();
        g_calls.clear();
        tick();
        EXPECT(std::none_of(g_calls.begin(), g_calls.end(), [](uint64_t c) { return c != kGetFrameCount && c != kThisThread && c != kPlayerPedId; })); // off is off
    } else if (what == "cleanup-faults") { // something in the clean-up faults as well: what comes after it is still done
        g_fault_id = native::kEntityExists;
        g_moment = [] { // the weather native faults in the clean-up
            busy();
            g_fault_times = 1;
            native::DOES_ENTITY_EXIST({101, 1});
            g_fault_id = 0xECE1B51627A201A3ull; g_fault_times = 5;
        };
        g_phase = 2; tick();
        EXPECT(switched_off() && g_controls && !g_mission_flag && g_trains && g_puppets.empty() && g_weather);
    } else if (what == "controls-fault") { // giving the controls back faults twice: the third time it works
        g_fault_id = native::kEntityExists;
        g_moment = [] { busy(); g_fault_times = 1; native::DOES_ENTITY_EXIST({101, 1}); g_fault_id = native::kSetPlayerControl; g_fault_times = 2; };
        g_phase = 2; tick();
        EXPECT(switched_off());
        all_back();
    } else if (what == "optional") { // one the plugin can do without: three faults and it is dropped, nothing else changes
        const uint64_t id = native::kSteerBias;
        g_fault_id = id; g_fault_times = 3;
        g_moment = [] { for (int i = 0; i < 3; ++i) native::SET_VEHICLE_STEER_BIAS({201, 1}, 0.1f); };
        if (!online) probe_natives(); // (a frame does it, once it has a session)
        EXPECT(readiness().can & mp::kAbleSteering);
        g_phase = 2; tick(); tick();
        if (!online) { probe_natives(); if (!g_core) new_session(mp::now_us()); }
        const mp::Ready q = readiness();
        EXPECT(!switched_off() && !native_exists(id) && q.lost == mp::kAbleSteering && !(q.can & mp::kAbleSteering) && q.faults == 3 && q.last_fault == id && !q.off);
        if (online) for (int i = 0; i < 150; ++i) { tick(); Sleep(10); }
    } else if (what == "frames") { // our own code faults, 300 frames in a row
        g_moment = [] { busy(); };
        g_phase = 2; tick();
        g_on_frame = [] { *reinterpret_cast<volatile int*>(8) = 1; };
        g_calls.clear();
        for (int i = 0; i < 299; ++i) tick();
        EXPECT(!switched_off());
        tick();
        EXPECT(switched_off());
        all_back();
        EXPECT(g_alive == std::set<uint64_t>{1});
    } else if (what == "speed") { // the game's speed: held at 1, and given back as its scripts last asked for it
        EXPECT(MH_Initialize() == MH_OK);
        hook_time_scale();
        EXPECT(time_scale_hooked());
        script_speed(0.3f);
        EXPECT(g_speed == (online ? 1.0f : 0.3f)); // not connected: its own; connected: held, and remembered
        g_moment = [] {
            busy();
            hold_time_scale(true); native::SET_TIME_SCALE(1.0f); g_scale_forced = true; // as a connected frame does
            EXPECT(g_speed == 1.0f);
            script_speed(0.5f);
            EXPECT(g_speed == 1.0f);
            undo_world();
            EXPECT(g_speed == 0.5f && !g_scale_forced);
            script_speed(0.8f);
            EXPECT(g_speed == 0.8f);
            hold_time_scale(true); native::SET_TIME_SCALE(1.0f); g_scale_forced = true;
            EXPECT(g_speed == 1.0f);
            g_fault_id = native::kEntityExists; g_fault_times = 1; // and when the plugin goes off for a fault
            native::DOES_ENTITY_EXIST({101, 1});
        };
        g_phase = 2; tick();
        EXPECT(switched_off() && g_speed == 0.8f);
        script_speed(0.4f);
        EXPECT(g_speed == 0.4f);
    } else if (what == "repair") { // a car of another player's, broken and then whole
        if (!online) { probe_natives(); if (!g_core) new_session(mp::now_us()); }
        g_moment = [] {
            static Puppet pu;
            static mp::Replica r;
            g_alive.insert(201);
            const Entity car{201, 1};
            const uint64_t t = mp::now_us();
            r.detail.known = mp::kCarEngine | mp::kCarDoors; r.detail.on = mp::kCarEngine; r.detail.open = 2;
            r.meta.look.known = mp::kLookBroken | mp::kLookTyres | mp::kLookWindows | mp::kLookHealth;
            r.meta.look.broken = 1; r.meta.look.tyres = 3; r.meta.look.windows = 4; r.meta.look.health = 500;
            g_calls.clear();
            apply_vehicle(pu, car, r, t + 1'000'000);
            EXPECT(!called(0x562E51A9867EED7Dull) && called(native::kSetTyreBurst) == 2 && called(native::kRemoveWindow) == 1);
            g_calls.clear();
            apply_vehicle(pu, car, r, t + 2'000'000);
            EXPECT(!called(native::kSetTyreBurst) && !called(native::kRemoveWindow)); // nothing is done twice
            r.meta.look.tyres = 1; // a tyre was changed: repaired, and the rest broken again
            apply_vehicle(pu, car, r, t + 3'000'000);
            EXPECT(called(0x562E51A9867EED7Dull) == 1 && called(native::kSetTyreBurst) == 1 && called(native::kRemoveWindow) == 1);
        };
        g_phase = 2; tick();
        EXPECT(!switched_off() && faults_total() == 0);
    } else if (what == "thrown") { // how a thing we threw ended: what the game says, not a guess
        if (!online) { probe_natives(); if (!g_core) new_session(mp::now_us()); }
        EXPECT(g_can.blast && g_can_track_projectile);
        g_moment = [] {
            const Entity me{1, 1};
            uint64_t t = mp::now_us();
            const auto one_throw = [&](bool boom, bool before) { // true: it was said to have gone off
                g_thrown = {}; g_blast_us = 0; g_boom = false;
                g_thing = 150; g_alive.insert(150);
                watch_thrown(me, t += 16'000);
                if (before) { g_boom = true; for (int i = 0; i < 20; ++i) watch_thrown(me, t += 16'000); }
                g_alive.erase(150); g_thing = 0;
                watch_thrown(me, t += 16'000);
                if (boom) g_boom = true;
                for (int i = 0; i < 20; ++i) watch_thrown(me, t += 16'000);
                EXPECT(std::none_of(g_thrown.begin(), g_thrown.end(), [](const Thrown& x) { return x.pid != 0; }));
                return g_blast_us != 0;
            };
            EXPECT(one_throw(true, false));   // gone, and something exploded there
            EXPECT(!one_throw(false, false)); // gone, and nothing did
            EXPECT(!one_throw(true, true));   // something was burning there all along: not known
            g_can.blast = false;
            EXPECT(!one_throw(true, false));  // the game cannot be asked: not known
            g_can.blast = true;
        };
        g_phase = 2; tick();
        EXPECT(!switched_off() && faults_total() == 0);
    } else if (what == "seat") { // the server has no seat for us in this car: out of it, once
        if (!online) { probe_natives(); if (!g_core) new_session(mp::now_us()); }
        g_moment = [] {
            const uint64_t t = mp::now_us();
            g_calls.clear();
            g_seat_told = {g_core->ride(), g_core->seat(), t};
            follow_seat({1, 1}, {201, 1}, false, t + 100'000);
            EXPECT(!called(native::kLeaveVehicle)); // a moment first
            follow_seat({1, 1}, {201, 1}, false, t + 400'000);
            follow_seat({1, 1}, {201, 1}, false, t + 500'000);
            EXPECT(called(native::kLeaveVehicle) == 1);
            g_seat_told = {g_core->ride(), g_core->seat(), t};
            follow_seat({1, 1}, {201, 1}, true, t + 400'000); // at the wheel: not moved
            EXPECT(called(native::kLeaveVehicle) == 1 && !g_seat_told.at_us);
        };
        g_phase = 2; tick();
        EXPECT(!switched_off());
    } else if (what == "cars") { // what the server calls the cars of this game
        if (!online) { probe_natives(); if (!g_core) new_session(mp::now_us()); }
        g_moment = [] {
            busy();
            EXPECT(sid_of({201, 1}) == 2000 && sid_of({202, 1}) == 2001 && sid_of({250, 1}) == mp::kNoLink && sid_of({}) == mp::kNoLink);
            g_mine[7].used = true; g_mine[7].kind = mp::Kind::Vehicle; g_mine[7].e = {250, 1};
            EXPECT(sid_of({250, 1}) == 7);
            g_mine[7].kind = mp::Kind::Ped;
            EXPECT(sid_of({250, 1}) == mp::kNoLink);
            g_mine[7] = {};
            EXPECT(g_can.boarding && g_can.engine);
        };
        g_phase = 2; tick();
        EXPECT(!switched_off() && faults_total() == 0);
    } else if (what == "addresses") { // the server's name gives an address where nobody answers, then one that does
        EXPECT(g_sock_state.load() == 2 || [] { for (int i = 0; i < 300 && g_sock_state.load() != 2; ++i) Sleep(10); return g_sock_state.load() == 2; }());
        tick();
        EXPECT(g_core && g_server.now() && g_sock[0] != INVALID_SOCKET);
        log("localhost is %s, %d in all", address_text(g_server.now()).c_str(), static_cast<int>(g_server.count()));
        SOCKET here[2]; // two of 127/8: what is sent to each is seen here
        Address at[2];
        for (int i = 0; i < 2; ++i) {
            sockaddr_in a{};
            a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(0x7F000001); int len = sizeof a;
            here[i] = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            u_long yes = 1; ioctlsocket(here[i], FIONBIO, &yes);
            EXPECT(bind(here[i], reinterpret_cast<sockaddr*>(&a), sizeof a) == 0 && getsockname(here[i], reinterpret_cast<sockaddr*>(&a), &len) == 0);
            memcpy(at[i].raw.data(), &a, sizeof a); at[i].len = sizeof a;
        }
        const auto got = [&](int i) { int n = 0; char b[2048]; while (recv(here[i], b, sizeof b, 0) > 0) ++n; return n; };
        const auto play = [&](int ms) { for (int i = 0; i < ms / 20; ++i) { tick(); Sleep(20); } };
        { std::lock_guard<std::mutex> lock(g_addr_mu); g_addr_said = {at[0], at[1]}; }
        g_addr_new = true;
        play(1500);
        EXPECT(got(0) > 0 && got(1) == 0 && address_text(g_server.now()) == address_text(&at[0]));
        play(4500);
        EXPECT(got(1) > 0 && g_server.now() && *g_server.now() == at[1]);
        play(4500);
        got(1);
        EXPECT(got(0) > 0 && !switched_off()); // and round again
    } else { printf("no such test: %s\n", what.c_str()); return 2; }
    if (online && switched_off()) EXPECT(g_core->closed() && readiness().off);
    g_quit = true;
    printf("%-16s %d checks, %d failed\n", what.c_str(), g_tests, g_bad);
    return g_bad ? 1 : 0;
}
} // namespace

int main(int argc, char** argv) { setvbuf(stdout, nullptr, _IONBF, 0); return argc == 2 ? run(argv[1]) : 2; }
