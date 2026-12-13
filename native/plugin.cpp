// vicemp.dll: the game adapter. It sits on our native hook (hook.hpp) and the engine's
// ClientCore. Each frame it sends the local player's state (and the car it is in, and its
// shots), draws one ped per remote player where that player is now (walking on its own
// legs, or seated in a car of the right model), and shares the street: of players close
// together one game's pedestrians and traffic are shown to all, the others' are held back.
// The car a player leaves stays parked for everyone, under the one id the server gave it,
// whoever drives it next; a player the server says is dead is dead here; the host's time of
// day and weather are everyone's. A shared ped's health is the server's count.
// A mission is run by one game: what its scripts made (the actors, their cars) is shown to
// everyone from whichever player's game has it, what the others do to those peds (and to
// street pedestrians) is done to the real ones, and those who were with the host when its
// mission moved it somewhere else are taken along.
//
// How the game is made to do these things (which natives, with which arguments) is what
// Kerosene and Kerosene Multi (Satanas1275) worked out in game; the code here is our own.
//
// Settings are in vicemp.ini beside the DLL (written with enabled=0 on the first run).
#include "hook.hpp"

#include "build_mark.hpp"
#include "client_core.hpp"
#include "logic.hpp"
#include "model_key.hpp"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "overlay.hpp"
#include "weather_hashes.inc"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <unordered_map>
#include <vector>

using namespace vmp;

namespace {

struct Settings {
    std::string identity; // this player's own key (vicemp.id), 64 hex digits
    bool enabled = false;
    std::string server = "127.0.0.1:30120";
    std::string name = "player";
    std::string password;   // the server's password, if it has one
    std::string server_key; // the server's public key (hex): when set, only that server is trusted
    uint64_t model = 0x6B13B6B43F959856ull; // player_story000_00: what a remote player looks like when it does not say
    uint64_t driver = 0;    // the ped put at the wheel of a shared street car (set in load_settings)
    bool walk = true, vehicles = true, shots = true, street = true, clear_street = true, world = true, restore_position = false;
    bool missions = true, npc_damage = true, follow_host = true, hold_missions = false;
    bool visible_shots = true, ped_states = true, vehicle_details = true, chat = true, name_tags = true;
    bool real_bullets = true, explosions = true, ped_tasks = true, mission_state = true, chat_focus = true;
    int chat_key = 'T', use_key = 'E';
    // Protocol 10.
    bool walk_late = true;
    bool away_state = true, marks = true, smooth_vehicles = true, smooth_peds = true, gait = true, quiet_street = true;
    bool time_scale = true, harden_puppets = true, check_models = true;
    float frame_budget_ms = 4.0f;
    bool trace = false;
    bool probe = false;
    float street_radius = 90.0f;
} g_cfg;

HMODULE g_module = nullptr;
SOCKET g_sock[2] = {INVALID_SOCKET, INVALID_SOCKET}; // IPv4 and IPv6: the server's name may stand for both
Addresses g_server; // (under the turn)
std::unique_ptr<mp::ClientCore> g_core;
Overlay g_overlay;
std::array<std::pair<mp::Shot, uint64_t>, 96> g_traces; // bullets, and where things blew up
size_t g_trace_at = 0;
std::array<std::pair<mp::Shot, uint64_t>, 32> g_flying;  // thrown and launched things in the air: one place each
std::vector<std::pair<mp::Shot, uint64_t>> g_effects;     // what is still to be done in the game for a shot heard, and when it was heard (done from frames only)
std::array<std::pair<std::wstring, uint64_t>, 32> g_chat_lines;
size_t g_chat_at = 0;
bool g_typing = false, g_t_down = false, g_control_off = false;
std::wstring g_chat_input;
size_t g_chat_cursor = 0;
int g_chat_scroll = 0;
// The session's mission as last drawn, and what this game has told of its own.
std::atomic<bool> g_mission_dirty{false};
std::wstring g_mission_note;
uint64_t g_mission_note_us = 0, g_mission_seen_us = 0, g_mission_since_us = 0, g_mission_died_us = 0;
bool g_mission_mine = false, g_was_cut = false;
uint8_t g_mission_stage = 0;
std::array<BYTE, 256> g_keys{};
Entity g_sample_car, g_sample_ped;
mp::Detail g_ped_detail, g_car_detail;
mp::VehicleLook g_car_look;
uint64_t g_next_ped_detail_us = 0, g_next_car_detail_us = 0;
uint64_t g_last_chat_us = 0, g_next_projectile_us = 0;
// The things we threw or launched that are still about, each with our number for it.
// `pos`, `vel`: where it was in the last frame it was seen in; `sent`: what the others were told last.
struct Thrown {
    Entity e;
    uint8_t pid = 0;
    uint32_t weapon = 0;
    mp::Vec3 pos, vel, sent;
    uint64_t from_us = 0, at_us = 0, sent_us = 0;
    bool past = false; // thrown in another of the server's worlds: nobody here is told of it
    uint64_t gone_us = 0, blast_us = 0; // when it was gone; when an explosion was first seen where it is (0: none)
};
std::array<Thrown, 8> g_thrown;
uint8_t g_next_pid = 0;
size_t g_thrown_turn = 0;
bool g_can_project = false, g_can_los = false, g_can_los_coord = false;
bool g_can_track_projectile = false;
// What of protocol 9's natives this game has (hook.hpp).
struct Can {
    bool cut = false, control = false, bone = false, top = false, rotation = false, bullet = false, explode = false, blast = false;
    bool tyres = false, windows = false, jump = false, climb = false, fall = false, swim = false, reload = false, chute = false, cover = false;
    bool task_jump = false, task_climb = false;
    // protocol 10
    bool loading = false, switching = false, time_scale = false, models = false, flee = false, parked = false, ambient = false;
    bool trains = false, boats = false, cops = false, gait = false, getting_in = false;
    bool model_kind = false, weapon_valid = false, passengers = false;
    bool release = false, enter = false, leave = false, player_dead = false, teleport = false, faded = false;
    // protocol 11
    bool wreck = false, fire = false, wreck_show = false, steer = false;
    // protocol 14
    bool boarding = false, engine = false;
    // protocol 15
    bool visible = false, ray = false, velocity = false;
} g_can;
EngineUnit g_engine_unit;
uint32_t g_natives_seen = 0;    // natives_generation() when g_can was last filled in
bool g_loading_disbelieved = false; // the game's "loading" answer made no sense: not asked again
bool g_kinds_trusted = false;   // the game's ped/vehicle model answers made sense for our own model
// What a frame of ours costs, smoothed, and how far out another game's street is shown:
// drawn in when frames cost more than frame_budget_ms, let out again when they cost less.
float g_draw_ms = 0; // the names and lines drawn over the picture, apart from the rest
uint32_t g_frames = 0; // since the last status line
float g_frame_ms = 0, g_frame_max_ms = 0, g_show_radius = 400.0f;
uint64_t g_next_budget_us = 0, g_next_away_us = 0, g_blast_us = 0, g_bullet_us = 0;
mp::Vec3 g_blast_pos;
bool g_use_down = false, g_models_trusted = false;
int g_refused_models = 0;
uint8_t g_world = 0;
int g_rot_votes = 0; // the game's rotation in degrees (up) or radians (down), by comparing with its heading
constexpr float kPi = 3.14159265358979323846f;

// What stands in this game for one remote thing: a player, a street pedestrian, a street car.
struct Puppet {
    Entity body;   // the ped (players, pedestrians) or the vehicle (street cars)
    Entity car;    // players: the car of ours they sit in
    Entity driver; // street cars: the ped at the wheel
    uint64_t body_model = 0, car_model = 0;
    Entity details_car;
    CarShown car_shown; // what of its car's looks has been done to `details_car`
    uint64_t car_detail_us = 0, horn_us = 0, ragdoll_us = 0;
    uint8_t gen = 0;
    bool seated = false;
    bool dead = false;  // players: shown dead, as the server says
    bool stands = false; // a car that stands where it was left (a player's, or the server's now)
    Entity seated_car;
    uint16_t car_sid = mp::kNoLink; // players: the server's id for `car`
    uint64_t car_left_us = 0;       // players: when it was last at that car's wheel
    uint8_t ped2 = 0;               // the posture bits last acted on
    int seat = 0;  // the seat it was last put in
    uint8_t seat_fails = 0; // checks in a row that found it not in the seat it was put in
    int pace = 0; // 0 stands, 1 walks, 2 runs, 3 sprints
    int hp = 0;   // another game's ped: its health here when last looked at (what it loses here is told to its owner)
    uint64_t check_us = 0, dead_us = 0;
    uint64_t task_us = 0, seat_us = 0;
    bool tilted = false; // a car of ours: last put leaning (it is levelled when its own game has it level again)
    uint16_t board_sid = mp::kNoLink; // players on foot: the car they were last seen getting into
    uint64_t enter_us = 0, leave_us = 0; // when it was sent walking into, or out of, a car (as the game animates it)
    float task_heading = 0;
    mp::Vec3 was_at, was_have; // on foot: where it was last put, and where the game then had it
    uint64_t placed_us = 0;
    float lift = 0; // how much higher this game stands it than its own game does
    uint64_t seen_us = 0; // when it was last checked that the game draws it
    float off = 0; // how far it has been from where it should be, summed: past a point it is put there outright
    int steer = -128; // a car: the wheel angle last set (degrees; -128 none yet)
};
std::unordered_map<uint16_t, Puppet> g_puppets; // by id
enum class Part { Body, Car, Driver };
struct Making {               // a creation under way
    SpawnTask task;
    int id = -1;               // what it is for; -1: none, -2: not wanted any more (what comes out is deleted), kForProbe: probe.hpp
    Part part = Part::Body;
    uint64_t model = 0;
    uint16_t car = mp::kNoLink;
} g_making[4];                 // the game makes things over some frames (0.2 to 0.8 s seen): a crowd one by one would take minutes
constexpr int kForProbe = -3;
bool making(int id) { for (const Making& m : g_making) if (m.id == id) return true; return false; }
bool making_any() { for (const Making& m : g_making) if (m.id != -1) return true; return false; }
void unwant(int id) { for (Making& m : g_making) if (m.id == id) m.id = -2; }
uint64_t g_spawn_retry_us = 0;
std::unordered_map<uint64_t, uint64_t> g_model_asked; // model key -> when it was last requested
// A thing whose creation keeps failing waits longer each time (5, 10, 20 ... 120 s), so the next
// one in line is made meanwhile: one model the game refuses never holds up everything else.
struct SpawnFail { uint64_t model = 0, until_us = 0; int n = 0; };
std::unordered_map<uint16_t, SpawnFail> g_spawn_fail;
uint32_t g_able_ever = 0, g_proven = 0; // mp::kAbleNames: what this game had the natives for at some time; what was seen to work
void proven(uint32_t bit) { g_proven |= bit; }
constexpr size_t kMaxEntityPuppets = 150, kMaxPuppets = 300; // what a server can make this game hold up, at most
constexpr float kMaxEntityShow = 800.0f;                     // and how far out a thing of anyone's is shown at all

// What this game shares of its own street, by index on the wire.
struct Mine {
    Entity e;
    bool used = false, seen = false;
    bool mission = false, dead = false; // a mission's (a script made it); dead, and listed as such for ten seconds
    uint64_t dead_us = 0;
    uint8_t gen = 0;
    mp::Kind kind = mp::Kind::Ped;
    uint64_t model = 0;
    mp::Vec3 pos, vel;
    float heading = 0, turn = 0; // turn: radians a second, smoothed (for its steering)
    uint64_t at_us = 0;
};
Mine g_mine[mp::kParkedK]; // the last index is the parked car's (see parked_entry)

mp::Vec3 g_prev_pos;
mp::Vec3 g_vel;
uint64_t g_prev_us = 0, g_next_send_us = 0, g_last_status_us = 0, g_session_start_us = 0, g_retry_at_us = 0, g_next_street_us = 0, g_last_fire_us = 0;
bool g_was_connected = false, g_jumped = false, g_warned = false, g_warned_version = false, g_was_shooting = false, g_was_authority = false;
uint8_t g_damage_life = 0;
int g_pending_damage = 0, g_shared = 0, g_shared_mission = 0;
// What other players' games did to peds of ours (from the server; applied on the next frame).
HarmBox g_harms;
// Protocol 11: a street car of ours another player took (the server's RelKind::Given, applied on
// the next frame), and the server's id for the car we drive changed (it granted us one).
GivenBox g_given;
bool g_car_changed = false;
// The server put us in another seat of the car than the one we are in here (someone was heard
// in it first), 0: it is full. Done here by follow_seat.
struct SeatTold { uint16_t car = mp::kNoLink; uint8_t seat = 0; uint64_t at_us = 0; } g_seat_told;
float g_prev_heading = 0, g_car_turn = 0; // our own car's turn rate, radians a second, smoothed (for its steering)
// Following whoever's mission runs here: who we were near and when, and that one's last jump ("ev.warp").
std::unordered_map<uint16_t, uint64_t> g_near_us;
std::atomic<bool> g_warp_dirty{false};
int g_warp_n = 0;
uint64_t g_own_trip_us = 0; // when we were last dead, or another character: a jump then is ours alone
bool g_mission_flag_set = false, g_listed = false;
uint64_t g_next_hold_us = 0;
Entity g_last_car;            // the car we last sat in: it stays ours where we left it
// The car we left, as the others are told of it (index kParkedK of what we own).
Entity g_parked_sent;
uint8_t g_parked_gen = 0;
mp::Vec3 g_parked_pos;
uint64_t g_parked_at_us = 0;
// A car is one thing with one id, whoever holds it. Ours: the car we drive or left and the
// id the server has for it (learned a second into driving it, so the id is this car's).
struct OwnCar { Entity e; uint16_t sid = mp::kNoLink; } g_own;
Entity g_drive_e, g_my_car, g_me; // (g_me: the local player's ped, last frame)
bool g_at_wheel = false;
int g_quiet = -1; // 1: trains, boats and cops are switched off here (another game's street)
uint64_t g_drive_us = 0;
// Between holders (its driver's puppet went, the parked entry is a moment away): kept by id
// for two seconds, for whoever shows it next.
struct Loose { Entity e; uint64_t model = 0, until_us = 0; };
std::unordered_map<uint16_t, Loose> g_loose;
uint8_t g_killed_life = 0;
bool g_killed = false;        // the server said we are dead and we have acted on it
// Whether this game let its player die of it. It may not (a moment its story protects, a trainer):
// tried again, then said (kAbleDying), so that the server does not wait for a death that never comes.
bool g_death_seen = false, g_death_failed = false;
int g_death_tries = 0, g_hp_whole = 0; // g_hp_whole: the most health our player was seen to have
uint64_t g_next_death_us = 0;
// The world's time and weather: what the server says, what we said ourselves, what we applied.
std::atomic<bool> g_world_dirty{false};
std::string g_sent_time, g_sent_weather, g_applied_time, g_applied_weather;
uint64_t g_next_world_us = 0;
bool g_weather_forced = false, g_was_host = false;
bool g_scale_forced = false; // the game's speed is held at 1
uint64_t g_next_clear_us = 0; // the next sweep of our own street life (see clear_street)

// A loading screen can stop frames for a long time. The keep-alive thread repeats
// the last state and reads the server's packets. It takes the same turn as a frame
// and never calls game natives. A busy turn is skipped, never taken away.
std::atomic_flag g_turn = ATOMIC_FLAG_INIT;
std::atomic<uint64_t> g_frame_us{0};
std::atomic<bool> g_quit{false};
std::atomic<int> g_sock_state{0}; // 2: the server's address is resolved and the socket made (by its own thread)
const char* g_identity_note = nullptr; // what load_identity had to say (it runs before the log is open)
struct Last {
    bool have = false;
    mp::Vec3 pos;
    float heading = 0;
    uint8_t flags = 0;
    mp::Meta meta;
    mp::Detail detail;
} g_last;
bool take() { return !g_turn.test_and_set(std::memory_order_acquire); }
void give() { g_turn.clear(std::memory_order_release); }

std::wstring dir_of_module() {
    wchar_t path[MAX_PATH];
    GetModuleFileNameW(g_module, path, MAX_PATH);
    std::wstring d = path;
    d.erase(d.find_last_of(L"\\/"));
    return d;
}

// This player's own key: made on the first run, kept in vicemp.id beside the DLL. A server
// keeps a name's saved place and health for the key that first used the name. Whoever has
// this file is this player: it is not to be shared.
// A file that is there but does not read as a key is never written over: that key may be the
// only one a server knows this player's name by. Without a usable key the player plays without one.
void load_identity() {
    const std::wstring path = dir_of_module() + L"\\vicemp.id";
    uint8_t seed[32];
    if (FILE* f = _wfopen(path.c_str(), L"rb")) {
        char buf[160] = "";
        const size_t n = fread(buf, 1, sizeof buf - 1, f);
        fclose(f);
        std::string hex(buf, n);
        if (hex.rfind("\xEF\xBB\xBF", 0) == 0) hex.erase(0, 3); // saved by an editor that marks UTF-8
        auto space = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
        while (!hex.empty() && space(hex.back())) hex.pop_back();
        while (!hex.empty() && space(hex.front())) hex.erase(0, 1);
        if (mp::from_hex(hex, seed, 32)) { g_cfg.identity = hex; return; }
        if (!hex.empty()) { g_identity_note = "vicemp.id is not a key (64 hex digits): playing without one, and the file is left as it is"; return; }
        // (empty: a write that never finished; there is no key in it to lose)
    } else if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) { g_identity_note = "vicemp.id cannot be read: playing without a key"; return; }
    if (!mp::random_bytes(seed, 32)) return;
    const std::string hex = mp::to_hex(seed, 32);
    FILE* f = _wfopen(path.c_str(), L"w");
    if (!f) return; // a key that cannot be kept is no identity: better none than a new one every run
    const bool ok = fputs(hex.c_str(), f) >= 0 && fputs("\n", f) >= 0;
    if (fclose(f) == 0 && ok) g_cfg.identity = hex;
}

void load_settings() {
    g_cfg.driver = model_key("a_m_y_skater_01");
    std::wstring path = dir_of_module() + L"\\vicemp.ini";
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) {
        if ((f = _wfopen(path.c_str(), L"w"))) {
            fputs("# vicemp: multiplayer. Restart the game after changing this file.\n"
                  "# 1 connects to the server below when the game starts.\nenabled=0\n"
                  "# The server: IP:PORT, NAME:PORT or [IPv6]:PORT (mp-server's default port is 30120).\nserver=127.0.0.1:30120\n"
                  "# Shown to the other players: 1-20 of A-Z a-z 0-9 _ . -\nname=player\n"
                  "# The server's password, if it has one (up to 128 bytes; spaces at its ends are not part of it).\npassword=\n"
                  "# Optional: the 'server key' line mp-server prints. When set, no other server is accepted.\nserver_key=\n"
                  "# Each of these can be switched off (0) if it misbehaves:\n"
                  "# walk: remote players and pedestrians walk on their own legs instead of sliding.\nwalk=1\n"
                  "# walk_late: who walks is drawn a moment (about 0.1 to 0.2 s) late, on the way it really went; 0: guessed ahead to now, which shakes.\nwalk_late=1\n"
                  "# vehicles: a remote player in a car is shown in a car of that model.\nvehicles=1\n"
                  "# shots: your shots are sent to the server, and its hits take your health.\nshots=1\n"
                  "# visible_shots: draw remote shots and tracked projectiles.\nvisible_shots=1\n"
                  "# ped_states: share and show changes in ped posture and aim.\nped_states=1\n"
                  "# vehicle_details: share lights, engine, doors, sirens, horn, paint and damage.\nvehicle_details=1\n"
                  "# chat: T to type, Enter to send, Escape to cancel, PageUp/PageDown for older lines.\nchat=1\n"
                  "# chat_key: the key that opens the chat line: a letter or digit, or a virtual-key number (e.g. 0x54).\nchat_key=T\n"
                  "# chat_focus: while you type, the game's own controls are switched off.\nchat_focus=1\n"
                  "# real_bullets: another player's shot is fired here as a real bullet of its weapon that does no damage.\nreal_bullets=1\n"
                  "# explosions: where another player's thrown or launched thing blew up, an explosion that does no damage.\nexplosions=1\n"
                  "# ped_tasks: remote players are told to jump and climb when theirs do.\nped_tasks=1\n"
                  "# mission_state: this game tells the server when it seems to run a mission (its actors, its cutscenes),\n# and shows the session's mission on screen.\nmission_state=1\n"
                  "# name_tags: show nearby players' names.\nname_tags=1\n"
                  "# street: pedestrians and traffic are shared between players who are close together.\nstreet=1\n"
                  "# clear_street: while another player's game populates the street, this game's own\n# pedestrians and traffic are removed (never mission ones, never your car).\nclear_street=1\n"
                  "# world: the time of day and the weather follow the session's host (the first player in).\nworld=1\n"
                  "# missions: what a mission of one player's game made (its actors, their cars) is shown to all.\nmissions=1\n"
                  "# npc_damage: what you do to another game's pedestrians and mission actors is done to the real ones.\nnpc_damage=1\n"
                  "# follow_host: when a mission moves the player whose game runs it and you were with it, you are taken along.\nfollow_host=1\n"
                  "# hold_missions: while another's mission runs in the world you are in, this game is told a mission is running,\n# so its own story starts none. Untested: leave 0 unless your own missions start on top of it.\nhold_missions=0\n"
                  "# restore_position: on connecting, go to where the server last saw this name (servers with a saved world).\nrestore_position=0\n"
                  "# away_state: tell the server when the game is not running (a loading screen), so you keep your place.\naway_state=1\n"
                  "# marks: show the places a server script marks, and send the use key (use_key) pressed in one.\nmarks=1\nuse_key=E\n"
                  "# smooth_vehicles, smooth_peds: other players' cars and peds are steered to where they should be\n# and not placed there every frame. Switch off if they drift or jitter.\nsmooth_vehicles=1\nsmooth_peds=1\n"
                  "# gait: walk, run or sprint as the other game says, not guessed from speed.\ngait=1\n"
                  "# quiet_street: while another game populates the street, also no parked cars, trains, boats and patrols of this game's own.\nquiet_street=1\n"
                  "# time_scale: the game runs at normal speed while connected; afterwards at the speed its scripts last asked for.\ntime_scale=1\n"
                  "# harden_puppets: the peds shown for other players do not flee.\nharden_puppets=1\n"
                  "# check_models: a model the game does not know is not asked for.\ncheck_models=1\n"
                  "# frame_budget_ms: when this plugin's part of a frame costs more, another game's street is shown less far out.\nframe_budget_ms=4\n"
                  "# trace: write vicemp-trace.csv: five times a second, where each player and thing near you should be, where it is,\n# its seat, and why it is not there yet. For finding faults; it grows by some MB an hour and stops at 100 MB.\ntrace=0\n"
                  "# probe: once, two minutes of measuring with a ped and a car in front of you (how they move, what a ray hits), into vicemp.log.\nprobe=0\n", f);
            fclose(f);
        }
        return;
    }
    std::string text;
    char chunk[4096];
    for (size_t n; (n = fread(chunk, 1, sizeof chunk, f)) > 0 && text.size() < 1'000'000;) text.append(chunk, n);
    bool bad_password = false;
    for (const auto& [k, v] : ini_pairs(text)) {
        if (k == "name" && !mp::valid_name(v)) log("vicemp.ini: '%s' cannot be a name (1 to 20 of A-Z a-z 0-9 _ . -): '%s' it is", v.c_str(), g_cfg.name.c_str());
        if (k == "enabled") g_cfg.enabled = v == "1";
        else if (k == "server") g_cfg.server = v;
        else if (k == "name" && mp::valid_name(v)) g_cfg.name = v;
        else if (k == "password") { g_cfg.password = v; bad_password = !mp::valid_password(v); }
        else if (k == "server_key") g_cfg.server_key = v;
        else if (k == "model") g_cfg.model = strtoull(v.c_str(), nullptr, 16);
        else if (k == "driver_model" && !v.empty()) g_cfg.driver = model_key(v);
        else if (k == "walk") g_cfg.walk = v != "0";
        else if (k == "walk_late") g_cfg.walk_late = v != "0";
        else if (k == "vehicles") g_cfg.vehicles = v != "0";
        else if (k == "shots") g_cfg.shots = v != "0";
        else if (k == "visible_shots") g_cfg.visible_shots = v != "0";
        else if (k == "ped_states") g_cfg.ped_states = v != "0";
        else if (k == "vehicle_details") g_cfg.vehicle_details = v != "0";
        else if (k == "chat") g_cfg.chat = v != "0";
        else if (k == "name_tags") g_cfg.name_tags = v != "0";
        else if (k == "real_bullets") g_cfg.real_bullets = v != "0";
        else if (k == "explosions") g_cfg.explosions = v != "0";
        else if (k == "ped_tasks") g_cfg.ped_tasks = v != "0";
        else if (k == "mission_state") g_cfg.mission_state = v != "0";
        else if (k == "chat_focus") g_cfg.chat_focus = v != "0";
        else if (k == "chat_key" && !v.empty()) {
            const int key = v.size() == 1 ? toupper(static_cast<unsigned char>(v[0])) : static_cast<int>(strtol(v.c_str(), nullptr, 0));
            const bool plain = (key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9') || (key >= VK_F1 && key <= VK_F12) || (key >= VK_OEM_1 && key <= VK_OEM_8);
            if (plain) g_cfg.chat_key = key;
        }
        else if (k == "street") g_cfg.street = v != "0";
        else if (k == "clear_street") g_cfg.clear_street = v != "0";
        else if (k == "world") g_cfg.world = v != "0";
        else if (k == "restore_position") g_cfg.restore_position = v == "1";
        else if (k == "missions") g_cfg.missions = v != "0";
        else if (k == "npc_damage") g_cfg.npc_damage = v != "0";
        else if (k == "follow_host") g_cfg.follow_host = v != "0";
        else if (k == "hold_missions") g_cfg.hold_missions = v == "1";
        else if (k == "street_radius") g_cfg.street_radius = static_cast<float>(atof(v.c_str()));
        else if (k == "away_state") g_cfg.away_state = v != "0";
        else if (k == "marks") g_cfg.marks = v != "0";
        else if (k == "smooth_vehicles") g_cfg.smooth_vehicles = v != "0";
        else if (k == "smooth_peds") g_cfg.smooth_peds = v != "0";
        else if (k == "gait") g_cfg.gait = v != "0";
        else if (k == "quiet_street") g_cfg.quiet_street = v != "0";
        else if (k == "time_scale") g_cfg.time_scale = v != "0";
        else if (k == "harden_puppets") g_cfg.harden_puppets = v != "0";
        else if (k == "check_models") g_cfg.check_models = v != "0";
        else if (k == "frame_budget_ms") g_cfg.frame_budget_ms = std::clamp(static_cast<float>(atof(v.c_str())), 0.5f, 50.0f);
        else if (k == "trace") g_cfg.trace = v == "1";
        else if (k == "probe") g_cfg.probe = v == "1";
        else if (k == "use_key" && !v.empty()) {
            const int key = v.size() == 1 ? toupper(static_cast<unsigned char>(v[0])) : static_cast<int>(strtol(v.c_str(), nullptr, 0));
            if ((key >= 'A' && key <= 'Z') || (key >= '0' && key <= '9') || (key >= VK_F1 && key <= VK_F12)) g_cfg.use_key = key;
        }
    }
    fclose(f);
    if (bad_password && g_cfg.enabled) { log("vicemp.ini: no server has that password (%s): not connecting", mp::kPasswordRule); g_cfg.enabled = false; }
}

// "1.2.3.4:30120", "host.name:30120" or "[::1]:30120": every address it stands for, IPv4 or IPv6,
// that there is a socket for. Blocks (a name lookup): only from its own thread, never a frame.
std::vector<Address> resolve_server(bool& literal) {
    std::vector<Address> out;
    auto colon = g_cfg.server.rfind(':');
    if (colon == std::string::npos) return out;
    std::string host = g_cfg.server.substr(0, colon), port = g_cfg.server.substr(colon + 1);
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    in6_addr a6; in_addr a4;
    literal = inet_pton(AF_INET, host.c_str(), &a4) == 1 || inet_pton(AF_INET6, host.c_str(), &a6) == 1;
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_protocol = IPPROTO_UDP;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0) return out;
    for (const addrinfo* r = res; r; r = r->ai_next) {
        const bool v6 = r->ai_family == AF_INET6;
        Address a;
        if ((!v6 && r->ai_family != AF_INET) || g_sock[v6] == INVALID_SOCKET || r->ai_addrlen > a.raw.size()) continue;
        memcpy(a.raw.data(), r->ai_addr, r->ai_addrlen);
        a.len = static_cast<int>(r->ai_addrlen); a.v6 = v6;
        out.push_back(a);
    }
    if (res) freeaddrinfo(res);
    return out;
}
std::string address_text(const Address* a) {
    char host[64] = "", port[8] = "";
    if (!a || getnameinfo(reinterpret_cast<const sockaddr*>(a->raw.data()), a->len, host, sizeof host, port, sizeof port, NI_NUMERICHOST | NI_NUMERICSERV) != 0) return "?";
    return a->v6 ? "[" + std::string(host) + "]:" + port : std::string(host) + ":" + port;
}
// Both kinds at once, whatever the name stands for now: a machine without IPv6 has no second one.
bool open_sockets() {
    static bool wsa_up = false;
    WSADATA wsa;
    if (!wsa_up && WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return false;
    wsa_up = true;
    for (const bool v6 : {false, true}) {
        if (g_sock[v6] != INVALID_SOCKET) continue;
        const SOCKET sock = socket(v6 ? AF_INET6 : AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock == INVALID_SOCKET) continue;
        u_long nonblocking = 1;
        ioctlsocket(sock, FIONBIO, &nonblocking);
        // Windows turns "nobody is listening on that port" into an error on the next recv, one
        // per packet sent: with the server down that would hide real packets. Switch it off.
        BOOL off = FALSE;
        DWORD got = 0;
        WSAIoctl(sock, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &off, sizeof off, nullptr, 0, &got, nullptr, nullptr);
        g_sock[v6] = sock; // (published to the frames by g_sock_state)
    }
    return g_sock[0] != INVALID_SOCKET || g_sock[1] != INVALID_SOCKET;
}
// The next datagram on either socket: its length, or 0 when there is none.
int receive(uint8_t* buf, int cap) {
    for (const SOCKET sock : g_sock) {
        if (sock == INVALID_SOCKET) continue;
        for (int i = 0; i < 64; ++i) {
            const int n = recv(sock, reinterpret_cast<char*>(buf), cap, 0);
            if (n > 0) return n;
            if (n == SOCKET_ERROR && WSAGetLastError() == WSAEMSGSIZE) continue; // longer than any of ours: not the server's
            break;
        }
    }
    return 0;
}

// A server given by name may move (a home connection's address changes): the name is looked up
// again every minute, and what it gives is handed to the frames, which decide (Addresses).
std::mutex g_addr_mu;
std::vector<Address> g_addr_said;
std::atomic<bool> g_addr_new{false};
void take_addresses() {
    if (!g_addr_new.exchange(false)) return;
    std::lock_guard<std::mutex> lock(g_addr_mu);
    g_server.offer(g_addr_said);
}

// Tries the server's address until it can be used (a name that does not resolve yet, the
// network not up at the game's start), every five seconds; then keeps looking the name up.
DWORD WINAPI open_socket_thread(LPVOID) {
    for (bool first = true, literal = false; !g_quit;) {
        std::vector<Address> said = open_sockets() ? resolve_server(literal) : std::vector<Address>{};
        const bool have = g_sock_state.load() == 2;
        if (!said.empty()) {
            { std::lock_guard<std::mutex> lock(g_addr_mu); g_addr_said = std::move(said); }
            g_addr_new = true; g_sock_state = 2;
            if (literal) return 0;
        } else if (!have && first) log("cannot use server address '%s' yet: trying again every 5 s", g_cfg.server.c_str());
        first = false;
        for (int i = 0, wait = g_sock_state.load() == 2 ? 60 : 5; i < wait && !g_quit; ++i) Sleep(1000);
    }
    return 0;
}

Vector3 v3(mp::Vec3 p) { return Vector3{p.x, p.y, p.z, 0}; }
// The game's heading is radians from +Y, anticlockwise: facing (-sin h, cos h).
float heading_along(float dx, float dy) { return std::atan2(-dx, dy); }

// Cars that were in our hands and are not now: one we left for another, one taken from another
// player. They stay here for the moment, so that the car the server keeps standing in its place is
// this one and not a second one inside it (own_double); then the game has them back.
struct Former { Entity e; uint64_t until_us = 0; bool held = false; }; // held: marked as a script's (by us)
std::vector<Former> g_former;
void former(Entity e, bool held, uint64_t now) {
    if (!e.valid()) return;
    for (Former& f : g_former) if (f.e == e) { f.until_us = now + 20'000'000; f.held |= held; return; }
    g_former.push_back({e, now + 20'000'000, held});
}
bool is_former(Entity e) { return std::any_of(g_former.begin(), g_former.end(), [&](const Former& f) { return f.e == e; }); }
void drop_former(Entity e) { std::erase_if(g_former, [&](const Former& f) { return f.e == e; }); }

// Never the car we sit in, never ourselves, whoever asks: only the handle is dropped then. (That
// car goes on as the player's own: it can be damaged again, and goes back to the game later.)
void delete_entity(Entity& e) {
    if (e.valid() && e == g_my_car && !native_faults(native::kEntityExists) && native::DOES_ENTITY_EXIST(e)) {
        native::SET_ENTITY_INVINCIBLE(e, 0);
        former(e, true, mp::now_us());
    }
    // (In the clean-up after a fault the native that faulted is not asked again: whether the
    // thing is still there is then not known, and a ped has another way to go.)
    if (e.valid() && !(e == g_my_car) && !(e == g_me) && (native_faults(native::kEntityExists) || native::DOES_ENTITY_EXIST(e))) {
        native::SET_ENTITY_AS_MISSION_ENTITY(e);
        if (!native_faults(native::kDeleteEntity)) native::DELETE_ENTITY(&e);
        else if (native::IS_ENTITY_A_PED(e)) native::DELETE_PED(&e);
    }
    e = Entity{};
}

// A car whose holder is gone. With an id it waits two seconds for whoever shows that id
// next (the car we sit in waits as long as we sit in it); without one it goes, unless we sit in it.
void let_go(uint16_t sid, Entity& e, uint64_t model, uint64_t now) {
    if (!e.valid()) return;
    if (!now || !mp::is_entity(sid) || !native::DOES_ENTITY_EXIST(e)) { delete_entity(e); return; } // (delete_entity leaves the car we sit in)
    Loose& l = g_loose[sid];
    if (l.e.valid() && !(l.e == e) && !(l.e == g_my_car)) delete_entity(l.e);
    l = {e, model, now + 2'000'000};
    e = Entity{};
}

// `now` 0: everything it has is deleted. Otherwise its car (a player's) or its body (a car
// that stood) may be about to be shown under the same id by another: it is let go, not deleted.
void remove_puppet(uint16_t id, uint64_t now = 0) {
    auto it = g_puppets.find(id);
    if (it == g_puppets.end()) return;
    Puppet& pu = it->second;
    delete_entity(pu.driver);
    if (mp::is_entity(id) && pu.stands) let_go(id, pu.body, pu.body_model, now);
    else if (mp::is_entity(id) && pu.body == g_my_car) let_go(id, pu.body, pu.body_model, now); // a street car whose wheel we took: kept by id until the server gives it to us
    else if (!(pu.body == g_my_car)) delete_entity(pu.body); // not from under us: a car whose wheel we took stays
    let_go(pu.car_sid, pu.car, pu.car_model, now);
    g_puppets.erase(it);
    unwant(id); // its creation is still running: what comes out is deleted
}

// The car the server calls `sid`, if this game has it already under another holder: a
// player's puppet that drove it, a car that stood, one let go a moment ago, or our own.
// It is taken from that holder. `self`: the puppet asking. `mine_ok`: the car we sit in may be
// taken too (a car that stands, or another player's to drive while we only ride in it).
bool is_ours(Entity e);
mp::Vec3 vec(Vector3 v);
Entity adopt_car(uint16_t sid, uint64_t model, uint16_t self, bool mine_ok) {
    if (!mp::is_entity(sid)) return {};
    auto usable = [&](Entity e, uint64_t m) { return e.valid() && m == model && (mine_ok || !(e == g_my_car)) && native::DOES_ENTITY_EXIST(e); };
    if (auto it = g_loose.find(sid); it != g_loose.end()) {
        Loose l = it->second;
        g_loose.erase(it);
        if (usable(l.e, l.model)) return l.e;
        if (l.e == g_my_car) g_loose[sid] = l; // ours to ride in still: it stays where it is
        else delete_entity(l.e);
    }
    for (auto& [id, pu] : g_puppets) {
        if (id == self) continue;
        if (mp::is_entity(id)) {
            if (id != sid || !pu.stands || !usable(pu.body, pu.body_model)) continue;
            Entity e = pu.body;
            pu.body = Entity{};
            return e;
        }
        if (pu.car_sid != sid || !usable(pu.car, pu.car_model)) continue;
        Entity e = pu.car;
        pu.car = Entity{}; pu.car_sid = mp::kNoLink; pu.seated = false;
        return e;
    }
    if (sid == g_own.sid && g_own.e.valid() && !(g_own.e == g_my_car) && native::DOES_ENTITY_EXIST(g_own.e) && native::GET_ENTITY_MODEL(g_own.e) == model) {
        Entity e = g_own.e; // it was ours: our real car goes on as theirs
        g_own = {};
        if (g_last_car == e) g_last_car = Entity{};
        native::SET_ENTITY_AS_MISSION_ENTITY(e);
        native::SET_ENTITY_INVINCIBLE(e, 1); // theirs to damage now
        return e;
    }
    return {};
}

// A car the server keeps standing may be one of this game's own that it is not known to be: the
// one we left before the last, or (a new session: ids are a session's) the one we have now. Two
// cars are never within 1.5 m of each other: of that model and there, it is that one.
Entity own_double(uint64_t model, mp::Vec3 at) {
    auto is = [&](Entity e) {
        return e.valid() && native::DOES_ENTITY_EXIST(e) && !is_ours(e) && native::GET_ENTITY_MODEL(e) == model && (vec(native::GET_ENTITY_COORDS(e)) - at).length2() < 1.5f * 1.5f;
    };
    for (const Former& f : g_former) if (!(f.e == g_my_car) && !(f.e == g_last_car) && is(f.e)) return f.e;
    if (is(g_last_car)) return g_last_car;
    return g_at_wheel && is(g_my_car) ? g_my_car : Entity{};
}

// The game's car for an id, wherever it is held (for someone who rides in it).
Entity car_by_sid(uint16_t sid) {
    if (!mp::is_entity(sid)) return {};
    if (sid == g_own.sid && g_own.e.valid()) return g_own.e;
    if (sid == g_core->my_car() && g_last_car.valid()) return g_last_car; // ours, in its first second
    if (auto it = g_puppets.find(sid); it != g_puppets.end() && (it->second.stands || g_core->replicas()[sid].meta.kind == mp::Kind::Vehicle)) return it->second.body;
    for (const auto& [id, pu] : g_puppets) if (!mp::is_entity(id) && pu.car_sid == sid) return pu.car;
    return {};
}

// And the other way: what the server calls a car of this game. One of our own street goes by its
// index there (an id below kMaxOwned), as we are never told its id. kNoLink: the others do not know it.
uint16_t sid_of(Entity car) {
    if (!car.valid()) return mp::kNoLink;
    if (car == g_own.e && mp::is_entity(g_own.sid)) return g_own.sid;
    if (car == g_last_car && mp::is_entity(g_core->my_car())) return g_core->my_car();
    for (const auto& [id, pu] : g_puppets) {
        if (mp::is_entity(id) && pu.body == car) return id;
        if (!mp::is_entity(id) && pu.car == car) return pu.car_sid;
    }
    for (const auto& [id, l] : g_loose) if (l.e == car) return id;
    for (int k = 0; k < mp::kParkedK; ++k) if (g_mine[k].used && g_mine[k].kind == mp::Kind::Vehicle && g_mine[k].e == car) return static_cast<uint16_t>(k);
    return mp::kNoLink;
}

// The server's id for the car we drive changed. If it is a car this game held for another
// (a street car of another game we took the wheel of, or one that stood), it is ours now:
// out of the puppets, hurt like any car, and sent on under that id.
void take_granted(uint16_t id, Entity my_car, bool at_wheel) {
    if (!mp::is_entity(id) || !my_car.valid() || !at_wheel) return;
    Entity e;
    if (auto it = g_puppets.find(id); it != g_puppets.end() && it->second.body == my_car) {
        Puppet& pu = it->second;
        e = pu.body; pu.body = Entity{};
        delete_entity(pu.driver); // the stand-in at its wheel (the game pulled it out as we got in)
        g_puppets.erase(it);
        unwant(id);
    } else if (auto lo = g_loose.find(id); lo != g_loose.end() && lo->second.e == my_car) {
        e = lo->second.e;
        g_loose.erase(lo);
    } else {
        for (auto& [who, pu] : g_puppets) { // the car a player's puppet had: that player is out of it
            if (mp::is_entity(who) || !(pu.car == my_car) || pu.car_sid != id) continue;
            e = pu.car;
            pu.car = Entity{}; pu.car_sid = mp::kNoLink; pu.seated = false;
            break;
        }
    }
    if (!e.valid()) return;
    native::SET_ENTITY_INVINCIBLE(e, 0);
    if (g_last_car.valid() && !(g_last_car == e)) former(g_last_car, false, mp::now_us());
    g_own = {e, id}; g_last_car = e;
    former(e, true, mp::now_us()); // (marked as a script's since it was made, or taken)
    static int said = 0;
    if (said < 10) { said++; log("the server gave us car %u: it is ours now", id); }
}

// The seat the server gave us, taken in this game too: otherwise we would see ourselves where
// the others see somebody else. 300 ms later, so that the one who sits there has been put there.
void chat_note(const std::wstring& text);
void follow_seat(Entity me, Entity my_car, bool at_wheel, uint64_t now) {
    if (!g_seat_told.at_us || now - g_seat_told.at_us < 300'000) return;
    const SeatTold told = g_seat_told;
    if (!my_car.valid() || at_wheel || told.car != g_core->ride() || told.seat != g_core->seat()) { g_seat_told = {}; return; } // out of it, or it changed since
    const int here = native::GET_SEAT_PED_IS_USING(me), want = told.seat - 1;
    if (told.seat && here == want) { g_seat_told = {}; return; }
    const bool there = told.seat >= 1 && (!g_can.passengers || want < native::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(my_car));
    if (there) {
        if (native::GET_PED_IN_VEHICLE_SEAT(my_car, want).valid()) {
            if (now - g_seat_told.at_us < 2'000'000) return; // whoever is shown there is being put elsewhere: a moment
        } else {
            g_seat_told = {};
            native::SET_PED_INTO_VEHICLE(me, my_car, want);
            log("the server gave us seat %d: someone else had ours", want);
            if (g_cfg.chat) chat_note(L"(someone had that seat: you were given another)");
            return;
        }
    }
    g_seat_told = {};
    if (g_can.leave) native::TASK_LEAVE_VEHICLE(me, my_car);
    log("no seat for us in that car%s", g_can.leave ? ": getting out" : "");
    if (g_cfg.chat) chat_note(L"(no free seat in that car)");
}

// Two got into one car at the same moment, each in its own game, and the server gave the wheel to
// the other: to everyone else we are on foot in the road then, and they are in our lap. Half a
// second of that and we move to a free seat, or get out.
void yield_wheel(Entity me, Entity my_car, uint16_t held, uint64_t now) {
    static uint64_t since = 0;
    const auto& reps = g_core->replicas();
    uint16_t who = mp::kNoLink;
    if (mp::is_entity(held) && g_core->my_car() != held)
        for (uint16_t id : g_core->live()) {
            const mp::Replica& r = reps[id];
            if (!mp::is_entity(id) && r.has_meta && (r.sample.flags & mp::kFlagVehicle) && r.meta.seat == 0 && r.meta.car == held && now - r.updated_local_us < 1'000'000) { who = id; break; }
        }
    if (who == mp::kNoLink) { since = 0; return; }
    if (!since) since = now;
    if (now - since < 500'000) return;
    since = 0;
    const int seats = g_can.passengers ? std::clamp(native::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(my_car), 0, 15) : 1;
    for (int seat = 0; seat < seats; ++seat) {
        if (native::GET_PED_IN_VEHICLE_SEAT(my_car, seat).valid()) continue;
        native::SET_PED_INTO_VEHICLE(me, my_car, seat);
        log("player %u got the wheel of car %u first: we are in seat %d", who, held, seat);
        if (g_cfg.chat) chat_note(L"(someone else got the wheel first)");
        return;
    }
    if (g_can.leave) native::TASK_LEAVE_VEHICLE(me, my_car);
    log("player %u got the wheel of car %u first, and there is no other seat: getting out", who, held);
}

bool is_ours(Entity e);
// A street car of ours (index k, generation gen) another player took the wheel of in their game:
// it is that player's car now, id `id`. It leaves our street list, its driver of ours goes, and it
// waits under that id for the taker's puppet (adopt_car), so there is one car, not two.
void give_away(int k, const GivenIn& g, Entity me, Entity my_car, uint64_t now) {
    if (k < 0 || k >= mp::kParkedK || !mp::is_entity(g.id)) return;
    Mine& x = g_mine[k];
    if (!x.used || x.gen != g.gen || x.kind != mp::Kind::Vehicle) return;
    Entity e = x.e;
    const uint64_t model = x.model;
    x.used = false; x.e = Entity{};
    if (!e.valid() || !native::DOES_ENTITY_EXIST(e)) return;
    if (e == my_car) { // we got in as well, and the server heard the other first: it waits under that id, and yield_wheel gives it up
        if (g_last_car == e) g_last_car = Entity{};
        if (g_own.e == e) g_own = {};
        native::SET_ENTITY_AS_MISSION_ENTITY(e);
        g_loose[g.id] = {e, model, now + 2'000'000};
        return;
    }
    Entity driver = native::GET_PED_IN_VEHICLE_SEAT(e, -1);
    if (driver.valid() && !(driver == me) && !native::IS_PED_A_PLAYER(driver) && !is_ours(driver) && !native::IS_ENTITY_A_MISSION_ENTITY(driver)) delete_entity(driver);
    native::SET_ENTITY_AS_MISSION_ENTITY(e); // ours to keep or delete, not the street's
    native::SET_ENTITY_INVINCIBLE(e, 1);     // like every car we hold for another player
    let_go(g.id, e, model, now);
    static int said = 0;
    if (said < 10) { said++; log("player %u took a street car of ours (now car %u)", g.holder, g.id); }
}

// True once the game has the model in memory; asks for it (again every second) until then.
// Models this plugin asked the game for, and when each was last wanted: one not wanted for
// 30 s (and not just made) is given back to the game, so it can let it go.
std::unordered_map<uint64_t, uint64_t> g_model_wanted;
void release_model(uint64_t key) {
    g_model_asked.erase(key);
    if (g_model_wanted.erase(key) && g_can.release) native::SET_MODEL_AS_NO_LONGER_NEEDED(key);
}
void release_unwanted_models(uint64_t now, bool all = false) {
    static uint64_t last = 0;
    if (!all && now - last < 5'000'000) return;
    last = now;
    for (auto it = g_model_wanted.begin(); it != g_model_wanted.end();) {
        const uint64_t key = it->first;
        if (!all && (now - it->second < 30'000'000 || std::any_of(std::begin(g_making), std::end(g_making), [&](const Making& m) { return m.id != -1 && m.model == key; }))) { ++it; continue; }
        it = g_model_wanted.erase(it);
        g_model_asked.erase(key);
        if (g_can.release) native::SET_MODEL_AS_NO_LONGER_NEEDED(key);
    }
}
bool model_ready(uint64_t key, uint64_t now) {
    if (!key) return false;
    if (auto it = g_model_wanted.find(key); it != g_model_wanted.end()) it->second = now;
    if (native::HAS_MODEL_LOADED(key)) return true;
    // A model another game named and this one does not have is never asked for. Only when
    // the game's own answer has been checked against a model we know it has (ours).
    if (g_models_trusted) {
        static std::unordered_map<uint64_t, bool> known; // asked of the game once each
        if (known.size() > 4096) known.clear();
        auto it = known.find(key);
        if (it == known.end()) {
            it = known.emplace(key, native::IS_MODEL_IN_CDIMAGE(key)).first;
            if (!it->second && g_refused_models < 10) { g_refused_models++; log("model %016llX is not in this game: not asked for", static_cast<unsigned long long>(key)); }
        }
        if (!it->second) return false;
    }
    if (g_model_asked.size() >= 256 && !g_model_asked.count(key)) {
        for (auto it = g_model_asked.begin(); it != g_model_asked.end();)
            it = now > it->second ? g_model_asked.erase(it) : std::next(it);
        if (g_model_asked.size() >= 256) return false;
    }
    if (g_model_wanted.size() >= 256 && !g_model_wanted.count(key)) return false;
    uint64_t& asked = g_model_asked[key];
    if (now >= asked) { asked = now + 1'000'000; native::REQUEST_MODEL(key); g_model_wanted[key] = now; }
    return false;
}

// A few things are made at a time. Everything that is wanted in a frame asks (and its model is
// requested); the one that matters most is begun at the frame's end: players and their cars
// before street life, then whatever is nearest.
struct Wanted { bool any = false; uint16_t id = 0; Part part = Part::Body; uint64_t model = 0; mp::Vec3 at; float heading = 0, score = 0; } g_wanted;
mp::Vec3 g_here;

// Is it a vehicle that is made for this part (else a ped)?
bool makes_vehicle(uint16_t id, Part part) {
    return part == Part::Car || (part == Part::Body && mp::is_entity(id) && g_core->replicas()[id].meta.kind == mp::Kind::Vehicle);
}
// A model another game named must be of the kind it is made as: a ped's model made as a car
// (or the other way round) is a creation the game refuses or never finishes. Only what the
// game says for sure is held against a model (it can fail to say "vehicle" of a real one).
bool model_kind_ok(uint64_t key, bool vehicle) {
    if (!g_kinds_trusted) return true;
    static std::unordered_map<uint64_t, uint8_t> kinds; // 1 a ped, 2 a vehicle, 0 the game does not say
    if (kinds.size() > 4096) kinds.clear();
    auto it = kinds.find(key);
    if (it == kinds.end()) it = kinds.emplace(key, static_cast<uint8_t>(native::IS_MODEL_A_PED(key) ? 1 : native::IS_MODEL_A_VEHICLE(key) ? 2 : 0)).first;
    return vehicle ? it->second != 1 : it->second != 2;
}
bool backed_off(uint16_t id, uint64_t model, uint64_t now) {
    auto it = g_spawn_fail.find(id);
    return it != g_spawn_fail.end() && it->second.model == model && now < it->second.until_us;
}
void spawn_failed(uint16_t id, uint64_t model, uint64_t now) {
    SpawnFail& f = g_spawn_fail[id];
    if (f.model != model) f = SpawnFail{model, 0, 0};
    f.n = std::min(f.n + 1, 16);
    f.until_us = now + std::min<uint64_t>(5'000'000ull << std::min(f.n - 1, 5), 120'000'000);
    if (f.n == 3) log("making %s %u (model %016llX) failed three times: tried less often", mp::is_entity(id) ? "thing" : "player", id, static_cast<unsigned long long>(model));
}
void want(uint16_t id, Part part, uint64_t model, mp::Vec3 at, float heading, uint64_t now) {
    if (backed_off(id, model, now) || !model_kind_ok(model, makes_vehicle(id, part)) || !model_ready(model, now)) return; // (its model is asked for whatever else is being made)
    if (now < g_spawn_retry_us || making(id) || !making(-1)) return;
    const float score = (at - g_here).length2() + (mp::is_entity(id) ? 1.0e6f : 0.0f);
    if (g_wanted.any && g_wanted.score <= score) return;
    g_wanted = {true, id, part, model, at, heading, score};
}
void spawn_begin_wanted(uint64_t now) {
    if (!g_wanted.any) return;
    const Wanted w = g_wanted;
    g_wanted = {};
    Making* m = std::find_if(std::begin(g_making), std::end(g_making), [](const Making& x) { return x.id == -1; });
    if (m == std::end(g_making) || now < g_spawn_retry_us) return;
    bool ok = makes_vehicle(w.id, w.part) ? spawn_vehicle_begin(w.model, v3(w.at), w.heading, m->task) : spawn_ped_begin(w.model, v3(w.at), w.heading, m->task);
    if (!ok) { g_spawn_retry_us = now + 1'000'000; spawn_failed(w.id, w.model, now); return; } // (the game may refuse this model, or anything for now)
    m->id = w.id; m->part = w.part; m->model = w.model;
    m->car = w.part == Part::Car ? g_core->replicas()[w.id].meta.car : mp::kNoLink;
}

// What probe.hpp has made goes the same way as everything else: not wanted any more, it is deleted
// when it comes out; past its time, it is set aside until it does.
bool begin_for_probe(bool vehicle, uint64_t model, mp::Vec3 at, float heading) {
    Making* m = std::find_if(std::begin(g_making), std::end(g_making), [](const Making& x) { return x.id == -1; });
    if (m == std::end(g_making)) return false;
    if (!(vehicle ? spawn_vehicle_begin(model, v3(at), heading, m->task) : spawn_ped_begin(model, v3(at), heading, m->task))) return false;
    m->id = kForProbe; m->part = Part::Body; m->model = model; m->car = mp::kNoLink;
    return true;
}
void probe_gets(Entity e); // not valid: the game made nothing

void finish_one(Making& m, uint64_t now) {
    Entity e;
    const int st = spawn_poll(m.task, e);
    if (st == 0) return;
    const int id = m.id;
    const Part part = m.part;
    const uint64_t made = m.model;
    const uint16_t for_car = m.car;
    m.id = -1;
    if (std::none_of(std::begin(g_making), std::end(g_making), [&](const Making& x) { return x.id != -1 && x.model == made; })) release_model(made); // made (or refused): what was made holds its model itself
    if (id == kForProbe) { probe_gets(st > 0 ? e : Entity{}); return; }
    if (st < 0) { g_spawn_retry_us = now + 1'000'000; if (id >= 0) spawn_failed(static_cast<uint16_t>(id), made, now); return; }
    if (id >= 0) g_spawn_fail.erase(static_cast<uint16_t>(id));
    const auto key = static_cast<uint16_t>(id);
    auto it = id >= 0 ? g_puppets.find(key) : g_puppets.end();
    if (it == g_puppets.end()) { delete_entity(e); return; } // what it was for is gone
    Puppet& pu = it->second;
    const mp::Replica& r = g_core->replicas()[key];
    const bool owned = mp::is_entity(key);
    // Creation can finish after the replica was removed, replaced, or given a different part.
    if (!r.valid || r.gen != pu.gen || (owned && !r.has_meta) || now - r.updated_local_us > 3'000'000) { delete_entity(e); return; }
    const bool vehicle = owned && r.meta.kind == mp::Kind::Vehicle;
    const uint64_t body_model = r.has_meta && r.meta.model ? r.meta.model : g_cfg.model;
    uint64_t model = body_model;
    if (part == Part::Car) {
        const bool drives = r.has_meta && (r.sample.flags & mp::kFlagVehicle) && r.meta.seat == 0 &&
                            mp::is_entity(for_car) && r.meta.car == for_car && r.meta.car == pu.car_sid && !pu.car.valid();
        model = drives ? r.meta.model2 : 0;
    } else if (part == Part::Driver) {
        const bool has_car = vehicle && pu.body_model == body_model && pu.body.valid() && native::DOES_ENTITY_EXIST(pu.body);
        model = has_car ? r.meta.model2 : 0;
    }
    if (model != made) { delete_entity(e); return; }
    native::SET_ENTITY_AS_MISSION_ENTITY(e);
    // Another game's ped can be hurt here (what it loses is told to its owner); everything
    // else we make cannot: a player's damage is the server's to decide.
    // (A ped the server keeps, put there by a script, is nobody's to hurt.)
    const bool npc = g_cfg.npc_damage && part == Part::Body && owned && r.meta.kind == mp::Kind::Ped && r.meta.owner != mp::kNoLink;
    if (!npc) native::SET_ENTITY_INVINCIBLE(e, 1);
    if (g_can.visible) native::SET_ENTITY_VISIBLE(e, true);
    if (g_cfg.harden_puppets && g_can.flee && (part == Part::Driver || (part == Part::Body && !vehicle))) native::SET_PED_FLEE_ATTRIBUTES(e, 0, false); // a ped: it stays where its own game has it
    if (part == Part::Car) { delete_entity(pu.car); pu.car = e; pu.car_model = made; pu.seated = false; pu.details_car = {}; pu.tilted = false; native::SET_VEHICLE_ENGINE_ON(e); }
    else if (part == Part::Driver) { delete_entity(pu.driver); pu.driver = e; native::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(e, 1); native::SET_PED_INTO_VEHICLE(e, pu.body, -1); }
    else {
        delete_entity(pu.body);
        pu.body = e; pu.body_model = made; pu.seated = false; pu.pace = 0; pu.dead = false; pu.enter_us = pu.leave_us = 0; pu.tilted = false;
        pu.hp = npc ? native::GET_ENTITY_HEALTH(e) : 0; pu.check_us = 0; pu.ped2 = 0; pu.details_car = {};
        // Its health is the server's count: a ped that comes into view hurt is hurt here too.
        if (npc && r.meta.look.known == mp::kLookHealth && r.meta.look.health > 0 && r.meta.look.health < pu.hp) {
            native::SET_ENTITY_HEALTH(e, r.meta.look.health);
            pu.hp = r.meta.look.health;
        }
        if (owned && mp::is_parked(r.meta)) {} // a car someone left: as it stands
        else if (vehicle) native::SET_VEHICLE_ENGINE_ON(e);
        else { native::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(e, 1); native::SET_PED_KEEP_TASK(e, 1); }
        if (!owned) log("player %d is shown", id);
    }
}
void spawn_finish(uint64_t now) {
    if (spawn_stalled()) { // one that ran past its time and finished after all: what it made is not wanted any more
        Entity late;
        if (spawn_reap(late) && late.valid()) delete_entity(late);
    }
    for (Making& m : g_making) if (m.id != -1) finish_one(m, now);
}

mp::Vec3 vec(Vector3 v);
// The game makes things undrawn, and may hide one again: looked at once a second. Only what is
// drawn is said to work (mp::kAbleNames).
void keep_drawn(Puppet& pu, bool is_car, uint64_t now) {
    if (!g_can.visible || now - pu.seen_us < 1'000'000) return;
    const bool first = !pu.seen_us;
    pu.seen_us = now;
    auto drawn = [&](Entity e, uint32_t able) {
        if (!e.valid() || e == g_my_car || !native::DOES_ENTITY_EXIST(e)) return;
        if (native::IS_ENTITY_VISIBLE(e)) { if (able) proven(able); return; }
        native::SET_ENTITY_VISIBLE(e, true);
        static int said = 0;
        if (!first && said < 20) { said++; log("the game had hidden a thing of another player's: shown again"); }
    };
    drawn(pu.body, is_car ? mp::kAbleCars : mp::kAblePeds);
    drawn(pu.car, mp::kAbleCars);
    drawn(pu.driver, 0);
}
// Steers `e` towards `at` by its velocity and leaves the game's physics running; false when
// it is too far off for that (or has been a little off for too long) and must be put there.
bool steer(Entity e, Puppet& pu, mp::Vec3 at, mp::Vec3 v, float gain, float most, const mp::Replica& r) {
    const mp::Vec3 err = at - vec(native::GET_ENTITY_COORDS(e));
    const float d = err.length();
    if (!std::isfinite(d) || d > 10.0f || (r.sample.flags & mp::kFlagTeleport)) { pu.off = 0; return false; }
    pu.off = d > 3.0f ? pu.off + d : std::max(0.0f, pu.off - 1.0f);
    if (pu.off > 30.0f) { pu.off = 0; return false; }
    mp::Vec3 push = err * gain; // never a shove: at most `most` m/s over its own speed
    if (const float len = push.length(); len > most) push = push * (most / len);
    native::SET_ENTITY_VELOCITY(e, v3(v + push));
    return true;
}

// A ped on foot is put where it should be every frame, with its tasks kept, and is on a walk task
// aimed far ahead, so the game plays its gait: measured in game (probe.hpp), that keeps it within
// some centimetres at the right gait, where steering it by the walk alone leaves it up to 4 m off
// (the animation is what moves a ped here, and knows three speeds; a velocity does nothing). The
// task is given again when the gait or the direction changes, or after 0.7 s.
struct EvenSums { double sum = 0; uint32_t n = 0; } g_even; // how far the speed walkers are seen to move at is from what it should be, frame by frame
void drive_on_foot(Puppet& pu, const mp::Replica& r, mp::Vec3 at, mp::Vec3 v, float heading, uint64_t now) {
    const float speed = std::sqrt(v.x * v.x + v.y * v.y);
    // Where the game has it now is what the last picture showed. It stands a ped on its own ground,
    // up to 0.2 m from the height its own game said: put back to that each time, it would hop.
    const mp::Vec3 have = vec(native::GET_ENTITY_COORDS(pu.body));
    const bool on_ground = !(r.detail.ped2 & (mp::kPedJump | mp::kPedClimb | mp::kPedFall | mp::kPedSwim | mp::kPedChute));
    const float dt = static_cast<float>(now - std::min(now, pu.placed_us)) * 1e-6f;
    if (pu.placed_us && dt > 0.001f && dt < 0.25f && (have - pu.was_at).length2() < 1.0f) {
        if (on_ground) pu.lift = std::clamp(pu.lift + (have.z - pu.was_at.z - pu.lift) * 0.15f, -0.35f, 0.35f);
        const float dx = have.x - pu.was_have.x, dy = have.y - pu.was_have.y;
        if (pu.pace > 0 && speed > 0.5f) { g_even.sum += std::fabs(std::sqrt(dx * dx + dy * dy) / dt - speed); g_even.n++; }
    } else pu.lift = 0;
    pu.was_at = at; pu.was_have = have; pu.placed_us = now;
    if (on_ground) at.z += pu.lift;
    const int pace = g_cfg.walk ? gait(speed, pu.pace, g_cfg.gait ? r.detail.move & mp::kMoveGait : 0) : 0;
    if (pace == 0) {
        if (pu.pace != 0) native::CLEAR_PED_TASKS(pu.body);
        // Standing where it should: left alone, so the game plays its idle and it does not twitch.
        const float dx = have.x - at.x, dy = have.y - at.y;
        const bool there = g_cfg.smooth_peds && g_cfg.walk && dx * dx + dy * dy < 0.04f && std::fabs(have.z - at.z) < (on_ground ? 0.4f : 0.2f);
        if (!there) {
            native::SET_ENTITY_COORDS_NO_OFFSET(pu.body, v3(at));
            native::SET_ENTITY_VELOCITY(pu.body, g_cfg.walk ? Vector3{} : v3(v));
        }
        if (!there || std::fabs(mp::wrap_angle(native::GET_ENTITY_HEADING(pu.body) - heading)) > 0.05f) native::SET_ENTITY_HEADING(pu.body, heading);
    } else {
        const float along = heading_along(v.x, v.y);
        if (pace != pu.pace || now - pu.task_us > 2'500'000 || std::fabs(mp::wrap_angle(along - pu.task_heading)) > 0.3f) {
            native::GoStraight g{};
            g.x = at.x + v.x / speed * 25.0f; g.y = at.y + v.y / speed * 25.0f; g.z = at.z;
            g.blend = static_cast<float>(pace); g.timeout_ms = 20000; g.heading = along;
            native::TASK_GO_STRAIGHT_TO_COORD(pu.body, g);
            pu.task_us = now; pu.task_heading = along;
        }
        native::SET_ENTITY_COORDS_NO_OFFSET(pu.body, v3(at), true); // keeps the task
        native::SET_ENTITY_HEADING(pu.body, heading);
    }
    pu.pace = pace;
}

// The unit this game's rotations are in, once comparing them with its headings (radians)
// has settled it: 1 degrees, -1 radians, 0 not known yet.
int rotation_unit() { return g_rot_votes >= 8 ? 1 : g_rot_votes <= -8 ? -1 : 0; }

// A car that moves is steered to where it should be, so its wheels, its springs and what it
// runs into stay the game's own; it is put there outright when it is far off, when what we
// know of it is old, and when it leans or points another way than its own game has it.
void place_vehicle(Entity car, const mp::Replica& r, mp::Vec3 at, float heading, bool fresh, Puppet* pu = nullptr) {
    // A car that leans hard (a ramp, on its side) is put there outright: steering keeps only its heading.
    const bool leans = std::abs(r.detail.tilt_pitch) > 10 || std::abs(r.detail.tilt_roll) > 10;
    if (pu && g_cfg.smooth_vehicles && fresh && !leans && r.sample.vel.length2() > 0.25f) {
        const float turn = mp::wrap_angle(heading - native::GET_ENTITY_HEADING(car));
        if (std::fabs(turn) < 0.6f && steer(car, *pu, at, r.sample.vel, 4.0f, 6.0f, r)) {
            if (std::fabs(turn) > 0.03f) native::SET_ENTITY_HEADING(car, heading - turn * 0.5f);
            return;
        }
    }
    native::SET_ENTITY_COORDS_NO_OFFSET(car, v3(at));
    const int unit = g_cfg.vehicle_details && g_can.rotation ? rotation_unit() : 0;
    if (unit && (r.detail.tilt_pitch || r.detail.tilt_roll)) { // nose up and lean, as its own game has them
        const float step = unit > 0 ? 180.0f / 128.0f : kPi / 128.0f;
        native::SET_ENTITY_ROTATION(car, Vector3{r.detail.tilt_pitch * step, r.detail.tilt_roll * step, unit > 0 ? heading * (180.0f / kPi) : heading, 0});
        if (pu) pu->tilted = true;
    } else if (unit && pu && pu->tilted) { // level again: the lean it was given is taken off
        native::SET_ENTITY_ROTATION(car, Vector3{0, 0, unit > 0 ? heading * (180.0f / kPi) : heading, 0});
        pu->tilted = false;
    } else native::SET_ENTITY_HEADING(car, heading);
    native::SET_ENTITY_VELOCITY(car, fresh ? v3(r.sample.vel) : Vector3{});
}

mp::Vec3 vec(Vector3 v) { return {v.x, v.y, v.z}; }

// How far a bullet from `from` along `dir` gets before the world stops it, as far as this
// game can tell: a ray against the map and what is on it (cars, peds, things; not plants and water).
// Without rays, the line of sight from the shooter to points along the way, halved nine times
// (to about half a metre in 300). 0: this build has neither.
float sight_reach(Entity me, mp::Vec3 from, mp::Vec3 dir) {
    if (!g_can_los_coord) return 0;
    const float far_m = 300.0f;
    if (native::CLEAR_LOS(me, v3(from + dir * far_m))) return far_m;
    float open = 0, shut = far_m;
    for (int i = 0; i < 9; ++i) {
        const float mid = (open + shut) * 0.5f;
        if (native::CLEAR_LOS(me, v3(from + dir * mid))) open = mid; else shut = mid;
    }
    return std::max(shut, 0.5f);
}
constexpr int kRayMap = 1, kRayBullet = 31; // what a ray asks about: the map alone, which is the same in every game; all that stops a bullet
// `wall`: what stopped it is the map. (Everything else may stand a little differently in another game.)
float bullet_reach(Entity me, mp::Vec3 from, mp::Vec3 dir, bool& wall) { // me: what it goes out of (ourselves, or the car we shoot from)
    wall = false;
    if (g_can.ray) {
        bool hit = false;
        Vector3 at{};
        if (native::RAY(v3(from), v3(from + dir * 300.0f), kRayBullet, me, hit, at)) {
            const float d = hit ? (vec(at) - from).length() : 300.0f;
            if (std::isfinite(d)) {
                bool map = false;
                if (hit && native::RAY(v3(from), v3(from + dir * (d + 0.2f)), kRayMap, me, map, at) && map) wall = std::fabs((vec(at) - from).length() - d) < 0.1f;
                return std::clamp(d, 0.5f, 300.0f);
            }
        }
    }
    return sight_reach(me, from, dir);
}

// What the server asks of us (mp::LookMsg): is a wall of the map between two points? Someone who
// stands is hidden only if head, middle and feet are.
mp::Sight look(Entity me, const mp::LookMsg& m) {
    if (!g_can.ray) return mp::Sight::Unknown;
    for (float up : {0.0f, 0.6f, -0.6f}) {
        bool hit = false;
        Vector3 at{};
        if (!native::RAY(v3(m.from), v3(m.to + mp::Vec3{0, 0, up}), kRayMap, me, hit, at)) return mp::Sight::Unknown;
        if (!hit) { proven(mp::kAbleRays); return mp::Sight::Open; }
        if (!m.body) break;
    }
    proven(mp::kAbleRays);
    return mp::Sight::Wall;
}

mp::Vec3 aim_direction(Entity ped, bool local) {
    const mp::Vec3 forward = vec(native::GET_ENTITY_FORWARD_VECTOR(ped));
    if (!local || !native::IS_AIM_CAM_ACTIVE()) return forward;
    const Vector3 rot = native::GET_GAMEPLAY_CAM_ROT();
    if (!std::isfinite(rot.x) || !std::isfinite(rot.z)) return forward;
    auto direction = [&](float units) {
        const float x = rot.x * units, z = rot.z * units;
        return mp::Vec3{-std::sin(z) * std::cos(x), std::cos(z) * std::cos(x), std::sin(x)};
    };
    const mp::Vec3 in_degrees = direction(kPi / 180.0f), in_radians = direction(1.0f);
    // The camera's units differ across environments. Compare with the view of our ped
    // until one interpretation is clearly the camera looking towards it.
    static int votes = 0;
    if (std::abs(votes) < 12) {
        mp::Vec3 to = vec(native::GET_ENTITY_COORDS(ped)) - vec(native::GET_GAMEPLAY_CAM_COORD());
        if (to.finite() && to.length2() > 0.25f) {
            mp::Vec3 d = to * (1.0f / to.length());
            const float degrees = (in_degrees - d).length2(), radians = (in_radians - d).length2();
            if (degrees < 0.4f && degrees + 0.6f < radians) ++votes;
            if (radians < 0.4f && radians + 0.6f < degrees) --votes;
        }
    }
    return votes >= 12 ? in_degrees : votes <= -12 ? in_radians : forward;
}

mp::Detail read_ped(Entity ped, bool local) {
    mp::Detail d;
    if (native::IS_PED_RAGDOLL(ped)) d.ped |= mp::kPedRagdoll;
    const uint32_t weapon = native::GET_CURRENT_PED_WEAPON(ped);
    if (weapon && weapon != 0x5595784Fu) { d.ped |= mp::kPedArmed; d.weapon = weapon; } // WEAPON_UNARMED in this build
    if (g_can.cover && (native::PED_STATE(native::kIntoCover, ped) || native::PED_STATE(native::kAimFromCover, ped))) d.ped |= mp::kPedCover;
    if (g_can.jump && native::PED_STATE(native::kPedJumping, ped)) d.ped2 |= mp::kPedJump;
    if (g_can.climb && native::PED_STATE(native::kPedClimbing, ped)) d.ped2 |= mp::kPedClimb;
    if (g_can.fall && native::PED_STATE(native::kPedFalling, ped)) d.ped2 |= mp::kPedFall;
    if (g_can.swim && native::PED_STATE(native::kPedSwimming, ped)) d.ped2 |= mp::kPedSwim;
    if (g_can.reload && native::PED_STATE(native::kPedReloading, ped)) d.ped2 |= mp::kPedReload;
    if (g_can.chute) { const int st = native::GET_PED_PARACHUTE_STATE(ped); if (st == 1 || st == 2) d.ped2 |= mp::kPedChute; } // opening, open
    if (g_cfg.gait && g_can.gait) d.move = native::PED_STATE(native::kPedSprinting, ped) ? 3 : native::PED_STATE(native::kPedRunning, ped) ? 2 : native::PED_STATE(native::kPedWalking, ped) ? 1 : 0;
    if (g_cfg.gait && g_can.getting_in && native::PED_STATE(native::kPedGettingIn, ped)) d.move |= mp::kMoveEnter;
    if (native::IS_PED_AIMING(ped) || (local && native::IS_AIM_CAM_ACTIVE())) {
        const mp::Vec3 dir = aim_direction(ped, local);
        if (dir.finite() && dir.length2() > 0.5f) {
            const float yaw = heading_along(dir.x, dir.y);
            d.ped |= mp::kPedAim;
            d.yaw = static_cast<uint8_t>(static_cast<int>(std::lround(yaw * (128.0f / kPi))) & 255);
            d.pitch = static_cast<int8_t>(std::lround(std::atan2(dir.z, std::hypot(dir.x, dir.y)) * (180.0f / kPi)));
        }
    }
    return d;
}

constexpr uint32_t kPrimaryPaint = 0xFDB508CBu, kSecondaryPaint = 0x96853611u;

// How far a car's front wheels are turned, worked out from how fast it turns at its speed (a
// wheelbase of 2.7 m; this build has no getter for the angle). False when it is too slow to tell.
bool steer_of(mp::Vec3 vel, float heading, float turn, int8_t& steer) {
    const float forward = -std::sin(heading) * vel.x + std::cos(heading) * vel.y; // heading 0 is +Y, anticlockwise
    if (!std::isfinite(forward) || !std::isfinite(turn) || std::fabs(forward) < 1.5f) return false;
    const float deg = std::atan(2.7f * turn / forward) * (180.0f / 3.14159265f);
    if (!std::isfinite(deg)) return false;
    steer = static_cast<int8_t>(std::clamp(static_cast<int>(std::lround(deg)), -40, 40));
    return true;
}

void read_vehicle(Entity car, Entity driver, mp::Detail& d, mp::VehicleLook& look) {
    d.known = mp::kCarEngine | mp::kCarLights | mp::kCarSiren | mp::kCarHorn | mp::kCarDoors;
    d.on = static_cast<uint8_t>((native::ENGINE_RUNNING(car) ? mp::kCarEngine : 0) |
        (native::HEADLIGHTS_ON(car) ? mp::kCarLights : 0) | (native::SIREN_ON(car) ? mp::kCarSiren : 0) |
        (driver.valid() && native::IS_PED_PRESSING_HORN(driver) ? mp::kCarHorn : 0));
    if (g_can.wreck) { d.known |= mp::kCarWrecked; if (native::IS_ENTITY_DEAD(car)) d.on |= mp::kCarWrecked; }
    if (g_can.fire) { d.known |= mp::kCarBurning; if (native::IS_ENTITY_ON_FIRE(car)) d.on |= mp::kCarBurning; }
    look.known = mp::kLookBroken;
    for (int door = 0; door < 6; ++door) {
        if (!native::HAS_DOOR(car, door)) continue;
        const auto bit = static_cast<uint8_t>(1 << door);
        if (native::DOOR_BROKEN(car, door)) look.broken |= bit;
        else if (native::DOOR_OPEN_RATIO(car, door) >= 0.1f) d.open |= bit;
    }
    float hp = native::BODY_HEALTH(car);
    if (std::isfinite(hp) && hp >= 0.0f && hp <= 1.0f) {
        look.known |= mp::kLookHealth;
        look.health = static_cast<uint16_t>(std::lround(hp * 100.0f) * 10);
    }
    if (g_can.engine) {
        const float engine = native::VEHICLE_ENGINE_HEALTH(car);
        const float was = g_engine_unit.full();
        g_engine_unit.look(engine, hp);
        if (!was && g_engine_unit.full()) log("a whole engine is %.0f in this game", static_cast<double>(g_engine_unit.full()));
        if (g_engine_unit.to_wire(engine, look.engine)) look.known |= mp::kLookEngine;
    }
    uint32_t a = native::PAINT_IN_SLOT(car, kPrimaryPaint), b = native::PAINT_IN_SLOT(car, kSecondaryPaint);
    if (native::IS_PAINT_ITEM(a)) look.primary = a;
    if (native::IS_PAINT_ITEM(b)) look.secondary = b;
    if (look.primary || look.secondary) look.known |= mp::kLookPaint;
    if (g_can.tyres) {
        look.known |= mp::kLookTyres;
        for (int wheel = 0; wheel < 8; ++wheel) if (native::TYRE_BURST(car, wheel)) look.tyres |= static_cast<uint8_t>(1 << wheel);
    }
    if (g_can.windows) {
        look.known |= mp::kLookWindows;
        // The game also says "not intact" of a window the car does not have (four of eight on a whole
        // saloon). Only one that was seen whole on a car of that model can be gone from it.
        static std::unordered_map<uint64_t, uint8_t> whole;
        if (whole.size() > 4096) whole.clear();
        uint8_t& has = whole[native::GET_ENTITY_MODEL(car)];
        for (int window = 0; window < 8; ++window) if (!native::WINDOW_INTACT(car, window)) look.windows |= static_cast<uint8_t>(1 << window);
        has |= static_cast<uint8_t>(~look.windows);
        look.windows &= has;
    }
    if (g_can.rotation) {
        const Vector3 rot = native::GET_ENTITY_ROTATION(car);
        if (std::isfinite(rot.x) && std::isfinite(rot.y) && std::isfinite(rot.z)) {
            // Its third part is the heading, which this game gives in radians: that settles the unit.
            if (std::abs(g_rot_votes) < 8) {
                const float h = native::GET_ENTITY_HEADING(car);
                const float as_deg = std::fabs(mp::wrap_angle(rot.z * (kPi / 180.0f) - h)), as_rad = std::fabs(mp::wrap_angle(rot.z - h));
                if (std::fabs(h) > 0.3f && as_deg < 0.05f && as_rad > 0.2f) ++g_rot_votes;
                else if (std::fabs(h) > 0.3f && as_rad < 0.05f && as_deg > 0.2f) --g_rot_votes;
            }
            if (const int unit = rotation_unit()) {
                const float to_steps = unit > 0 ? 128.0f / 180.0f : 128.0f / kPi;
                auto steps = [&](float a) { return static_cast<int8_t>(std::clamp(static_cast<int>(std::lround(a * to_steps)), -127, 127)); };
                d.tilt_pitch = steps(rot.x); d.tilt_roll = steps(rot.y);
                if (std::abs(d.tilt_pitch) < 2) d.tilt_pitch = 0; // level, near enough: nothing to say
                if (std::abs(d.tilt_roll) < 2) d.tilt_roll = 0;
            }
        }
    }
}

void apply_vehicle(Puppet& pu, Entity car, const mp::Replica& r, uint64_t now) {
    if (!g_cfg.vehicle_details) return;
    const mp::Detail& d = r.detail;
    if (!(pu.details_car == car)) {
        pu.details_car = car;
        pu.car_shown = {};
        pu.car_detail_us = pu.horn_us = 0;
        pu.steer = -128;
    }
    // Its front wheels, as its own game turns them: set when they turn two degrees or more.
    if (g_can.steer && (d.known & mp::kCarSteer) && std::abs(d.steer - pu.steer) >= 2) {
        pu.steer = d.steer;
        native::SET_VEHICLE_STEER_BIAS(car, std::clamp(d.steer / 40.0f, -1.0f, 1.0f));
    }
    const CarWork w = car_work(pu.car_shown, d, r.meta.look, {g_can.wreck_show, g_can.tyres, g_can.windows, g_can.engine && g_engine_unit.full() > 0});
    if (w.any() && now - pu.car_detail_us >= (w.repair ? 500'000u : 100'000u)) {
        const CarShown& t = w.then;
        if (w.revive) native::SET_VEHICLE_UNDRIVEABLE(car, false);
        if (w.repair) native::REPAIR_VEHICLE(car); // everything is whole: what is still broken is broken again below
        // Wrecked there: dead here too, its engine off and smoking (no explosion and no fire: either
        // could hurt whoever stands near it in this game).
        if (w.wreck) { native::SET_ENGINE_RUNNING(car, false); native::SET_VEHICLE_UNDRIVEABLE(car, true); native::SET_VEHICLE_ENGINE_HEALTH(car, 0.0f); native::SET_BODY_HEALTH(car, 0.0f); }
        else if (w.burn) native::SET_VEHICLE_ENGINE_HEALTH(car, 0.0f);
        for (int i = 0; i < 8; ++i) {
            if (w.burst & (1 << i)) native::BURST_TYRE(car, i);
            if (w.smash & (1 << i)) native::REMOVE_WINDOW(car, i);
        }
        if ((w.switches & mp::kCarEngine) && !(t.on & mp::kCarWrecked)) native::SET_ENGINE_RUNNING(car, (t.on & mp::kCarEngine) != 0);
        if (w.switches & mp::kCarLights) native::SET_HEADLIGHTS(car, (t.on & mp::kCarLights) != 0);
        if (w.switches & mp::kCarSiren) native::SET_SIREN(car, (t.on & mp::kCarSiren) != 0);
        if ((w.switches & mp::kCarHorn) && !(t.on & mp::kCarHorn)) native::STOP_HORN(car);
        if (w.health) native::SET_BODY_HEALTH(car, t.look.health / 1000.0f);
        if (w.engine) native::SET_VEHICLE_ENGINE_HEALTH(car, g_engine_unit.to_game(t.look.engine));
        if (w.primary && native::IS_PAINT_ITEM(t.look.primary)) native::FIT_PAINT(car, t.look.primary);
        if (w.secondary && native::IS_PAINT_ITEM(t.look.secondary)) native::FIT_PAINT(car, t.look.secondary);
        for (int door = 0; door < 6; ++door) {
            const int bit = 1 << door;
            if (!((w.tear | w.open | w.shut) & bit) || !native::HAS_DOOR(car, door)) continue;
            if (w.tear & bit) native::BREAK_DOOR(car, door);
            else if (w.open & bit) native::OPEN_DOOR(car, door);
            else native::SHUT_DOOR(car, door);
        }
        pu.car_shown = t; pu.car_detail_us = now;
    }
    if ((pu.car_shown.on & mp::kCarHorn) && (d.on & mp::kCarHorn) && now - pu.horn_us >= 500'000) {
        pu.horn_us = now;
        native::PLAY_HORN(car);
    }
}

std::wstring wide(const std::string& text) {
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (n <= 0) return std::wstring(text.begin(), text.end()); // older scripts may print single-byte text
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), out.data(), n);
    return out;
}

std::string narrow(std::wstring_view text) {
    char out[mp::kMaxChat];
    const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), out, sizeof out, nullptr, nullptr);
    return n > 0 ? std::string(out, static_cast<size_t>(n)) : std::string{};
}

// While a line is typed the game's own controls are off (the keys would drive the
// player); they come back when typing ends, however it ends. This build's table has no
// IS_PLAYER_CONTROL_ON, so whether the game itself holds the controls is told from what it
// holds them for: a cutscene, the player dead, a teleport or a player switch under way, the
// screen faded out. Then they are not taken, and not handed back either (the game gives them
// back itself when it is done). Only controls this plugin took are ever given back.
bool game_holds_controls() {
    if (g_can.cut && native::IS_CUTSCENE_PLAYING()) return true;
    if (g_can.player_dead && native::IS_PLAYER_DEAD()) return true;
    if (g_can.teleport && native::IS_PLAYER_TELEPORT_ACTIVE()) return true;
    if (g_can.switching && native::IS_PLAYER_SWITCH_IN_PROGRESS()) return true;
    if (g_can.faded && native::IS_SCREEN_FADED_OUT()) return true;
    return false;
}
void chat_focus(bool typing) {
    if (!g_cfg.chat_focus || !g_can.control || typing == g_control_off) return;
    const bool held = game_holds_controls();
    if (typing && held) return;            // the game has them: nothing to take
    if (!held) native::SET_PLAYER_CONTROL(!typing); // (held while we had them: the game hands them back itself)
    g_control_off = typing;
}
void chat_note(const std::wstring& text) { g_chat_lines[g_chat_at++ % g_chat_lines.size()] = {text, mp::now_us()}; }
void chat_close() { g_typing = false; g_chat_input.clear(); g_chat_cursor = 0; g_chat_scroll = 0; }

void chat_input(uint64_t now) {
    if (!g_cfg.chat) return;
    const bool t = (GetAsyncKeyState(g_cfg.chat_key) & 0x8000) != 0;
    if (!g_overlay.foreground()) { g_t_down = t; if (g_typing) chat_close(); chat_focus(false); return; }
    if (!g_typing && t && !g_t_down) {
        g_typing = true; g_chat_cursor = 0; g_chat_scroll = 0;
        for (int key = 0; key < 256; ++key) g_keys[key] = (GetAsyncKeyState(key) & 0x8000) ? 0x80 : 0;
    }
    g_t_down = t;
    chat_focus(g_typing);
    if (!g_typing) return;
    std::array<BYTE, 256> keys{};
    for (int key = 0; key < 256; ++key) keys[key] = (GetAsyncKeyState(key) & 0x8000) ? 0x80 : 0;
    for (int key : {VK_CAPITAL, VK_NUMLOCK, VK_SCROLL}) keys[key] |= static_cast<BYTE>(GetKeyState(key) & 1);
    auto pressed = [&](int key) { return (keys[key] & 0x80) && !(g_keys[key] & 0x80); };
    // One step over a character, whole: a pair of surrogates is one.
    auto back = [&](size_t at) { if (at) --at; if (at && g_chat_input[at] >= 0xDC00 && g_chat_input[at] <= 0xDFFF) --at; return at; };
    auto forth = [&](size_t at) { if (at < g_chat_input.size()) ++at; if (at < g_chat_input.size() && g_chat_input[at] >= 0xDC00 && g_chat_input[at] <= 0xDFFF) ++at; return at; };
    g_chat_cursor = std::min(g_chat_cursor, g_chat_input.size());
    if (pressed(VK_ESCAPE)) chat_close();
    else if (pressed(VK_RETURN)) {
        const std::string line = narrow(g_chat_input);
        if (line.empty()) chat_close();
        else if (!mp::valid_chat(line)) chat_note(L"(not sent: that line cannot be sent)");
        else if (now - g_last_chat_us < 1'050'000) chat_note(L"(wait a second between lines)");
        else if (g_core->send_chat(line)) { g_last_chat_us = now; chat_close(); }
    }
    else if (pressed(VK_LEFT)) g_chat_cursor = back(g_chat_cursor);
    else if (pressed(VK_RIGHT)) g_chat_cursor = forth(g_chat_cursor);
    else if (pressed(VK_HOME)) g_chat_cursor = 0;
    else if (pressed(VK_END)) g_chat_cursor = g_chat_input.size();
    else if (pressed(VK_PRIOR)) g_chat_scroll = std::min(g_chat_scroll + 6, static_cast<int>(g_chat_lines.size()) - 8);
    else if (pressed(VK_NEXT)) g_chat_scroll = std::max(g_chat_scroll - 6, 0);
    else if (pressed(VK_BACK)) {
        const size_t from = back(g_chat_cursor);
        g_chat_input.erase(from, g_chat_cursor - from);
        g_chat_cursor = from;
    } else if (pressed(VK_DELETE)) g_chat_input.erase(g_chat_cursor, forth(g_chat_cursor) - g_chat_cursor);
    else {
        const HKL layout = GetKeyboardLayout(GetWindowThreadProcessId(GetForegroundWindow(), nullptr));
        for (UINT key = VK_SPACE; key < 255; ++key) {
            if (!pressed(static_cast<int>(key))) continue;
            wchar_t chars[8]{};
            const int n = ToUnicodeEx(key, MapVirtualKeyExW(key, MAPVK_VK_TO_VSC, layout), keys.data(), chars, 8, 4, layout);
            if (n <= 0 || n > 8) continue;
            const std::wstring before = g_chat_input;
            g_chat_input.insert(g_chat_cursor, chars, static_cast<size_t>(n));
            std::string line = narrow(g_chat_input);
            if (line.empty() || !mp::valid_value(line)) g_chat_input = before;
            else g_chat_cursor += static_cast<size_t>(n);
        }
    }
    g_keys = keys;
    chat_focus(g_typing);
}

// Where a ped's name goes: over its head. The head bone when the game gives one that is
// where a head can be; else the top of its model; else a usual height.
mp::Vec3 over_head(Entity ped, uint64_t model, mp::Vec3 at) {
    if (g_can.bone) {
        const mp::Vec3 head = vec(native::GET_PED_BONE_COORDS(ped, native::kHeadBone));
        const mp::Vec3 d = head - at;
        if (head.finite() && d.x * d.x + d.y * d.y < 1.5f * 1.5f && d.z > -1.2f && d.z < 2.2f && d.length2() > 0.01f) return head + mp::Vec3{0, 0, 0.32f};
    }
    static std::unordered_map<uint64_t, float> tops;
    if (g_can.top && model) {
        auto it = tops.find(model);
        if (it == tops.end()) {
            float top = 0;
            if (tops.size() > 256) tops.clear();
            it = tops.emplace(model, native::MODEL_TOP(model, top) ? top : 0.0f).first;
        }
        if (it->second > 0) return at + mp::Vec3{0, 0, it->second + 0.25f};
    }
    return at + mp::Vec3{0, 0, 1.2f};
}

bool draw_ray(mp::Vec3 from, mp::Vec3 to, COLORREF colour) {
    float x, y, tx, ty;
    if (!native::WORLD_TO_SCREEN(v3(from), x, y) || !native::WORLD_TO_SCREEN(v3(to), tx, ty)) return false;
    g_overlay.line(x, y, tx, ty, colour);
    return true;
}

void draw_scene(Entity me, mp::Vec3 here, uint64_t now) {
    if (!(g_cfg.chat || g_cfg.name_tags || g_cfg.ped_states || g_cfg.visible_shots || g_cfg.mission_state) || !g_overlay.begin(g_module)) return;
    // A frame that faults while it draws gives the bitmap back (the overlay's thread waits for it).
    struct Finish { bool done = false; ~Finish() { if (!done) g_overlay.cancel(); } } finish;
    if (g_can_project && g_cfg.visible_shots) {
        for (const auto& [s, heard] : g_traces) {
            if (!heard) continue;
            if (s.kind == mp::ShotKind::Exploded) { // where something blew up: a star, for half a second
                float x, y;
                if (now - heard > 500'000 || !native::WORLD_TO_SCREEN(v3(s.origin), x, y)) continue;
                const float grow = 0.006f + 0.02f * static_cast<float>(now - heard) / 500'000.0f;
                for (int i = 0; i < 8; ++i) {
                    const float a = static_cast<float>(i) * (kPi / 4.0f);
                    g_overlay.line(x + std::cos(a) * grow * 0.3f, y + std::sin(a) * grow * 0.5f, x + std::cos(a) * grow, y + std::sin(a) * grow * 1.7f, RGB(255, 150, 60));
                }
                continue;
            }
            if (s.kind != mp::ShotKind::Bullet || now - heard > 130'000) continue;
            const auto it = g_puppets.find(s.shooter);
            if (it == g_puppets.end() || it->second.gen != s.gen || !it->second.body.valid()) continue;
            const Entity ped = it->second.body;
            if (g_can_los && !native::CLEAR_LOS(me, ped)) continue;
            mp::Vec3 from = vec(native::GET_ENTITY_COORDS(ped)) + mp::Vec3{0, 0, 0.4f} + s.dir * 0.6f;
            const float range = std::min(s.reach_dm / 10.0f, 20.0f);
            for (float scale : {1.0f, 0.5f, 0.125f}) {
                mp::Vec3 to = from + s.dir * (range * scale);
                if (g_can_los_coord && !native::CLEAR_LOS(ped, v3(to))) continue;
                if (draw_ray(from, to, RGB(255, 218, 138))) break;
            }
        }
        for (const auto& [s, heard] : g_flying) { // a thrown thing: a cross where it is by now
            // What lies still or sticks somewhere is said twice a second, what flies far more often.
            if (!heard || now - heard > (s.dir.length2() > 0 ? 400'000u : 1'600'000u)) continue;
            const mp::Vec3 at = s.origin + s.dir * (static_cast<float>(std::min<uint64_t>(now - heard, 250'000)) * 1e-6f);
            float x, y;
            if ((!g_can_los_coord || native::CLEAR_LOS(me, v3(at))) && native::WORLD_TO_SCREEN(v3(at), x, y)) {
                g_overlay.line(x - 0.003f, y, x + 0.003f, y, RGB(255, 181, 72));
                g_overlay.line(x, y - 0.004f, x, y + 0.004f, RGB(255, 181, 72));
            }
        }
    }
    if (g_can_project && (g_cfg.name_tags || g_cfg.ped_states)) for (const auto& [id, pu] : g_puppets) {
        const auto& r = g_core->replicas()[id];
        const bool player = !mp::is_entity(id);
        if (!pu.body.valid() || pu.dead || !r.valid || (!player && r.meta.kind != mp::Kind::Ped)) continue;
        const bool named = player && g_cfg.name_tags && !r.name.empty();
        const uint8_t state = g_cfg.ped_states ? r.detail.ped : 0, more = g_cfg.ped_states ? r.detail.ped2 : 0;
        if (!named && !state && !more) continue;
        mp::Vec3 at = g_core->render_pos(r, now);
        if ((at - here).length2() > 900.0f || (g_can_los && !native::CLEAR_LOS(me, pu.body))) continue;
        at = vec(native::GET_ENTITY_COORDS(pu.body));
        float x, y;
        if (native::WORLD_TO_SCREEN(v3(pu.seated ? at + mp::Vec3{0, 0, 1.2f} : over_head(pu.body, pu.body_model, at)), x, y)) {
            if (named) g_overlay.text(x, y, wide(r.name), true);
            const wchar_t* status = state & mp::kPedRagdoll ? L"Ragdoll" : more & mp::kPedChute ? L"Parachute" : more & mp::kPedSwim ? L"Swimming" :
                                    more & mp::kPedClimb ? L"Climbing" : more & mp::kPedJump ? L"Jumping" : more & mp::kPedFall ? L"Falling" :
                                    state & mp::kPedCover ? L"In cover" : more & mp::kPedReload ? L"Reloading" :
                                    state & mp::kPedAim ? L"Aiming" : state & mp::kPedArmed ? L"Weapon drawn" : nullptr;
            if (status) g_overlay.text(x, y + (named ? 0.018f : 0.0f), status, true);
        }
        if (state & mp::kPedAim) {
            const float yaw = r.detail.yaw * (kPi / 128.0f), pitch = r.detail.pitch * (kPi / 180.0f);
            const mp::Vec3 from = at + mp::Vec3{0, 0, 0.4f};
            const mp::Vec3 to = from + mp::Vec3{-std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch), std::sin(pitch)} * 2.0f;
            if (!g_can_los_coord || native::CLEAR_LOS(pu.body, v3(to))) draw_ray(from, to, RGB(132, 208, 249));
        }
    }
    if (g_cfg.marks && g_can_project) for (const auto& [n, mk] : g_core->marks()) { // what a server script marked, in our world
        if (mk.kind == mp::MarkKind::None || mk.world != g_core->world()) continue;
        const float d = (mk.pos - here).length();
        float x, y;
        if (d > 2000.0f || !native::WORLD_TO_SCREEN(v3(mk.pos + mp::Vec3{0, 0, 1.0f}), x, y)) continue;
        wchar_t line[96];
        const bool in = d <= mk.radius;
        if (mk.kind == mp::MarkKind::Use && in) swprintf(line, 96, L"%ls  [%lc]", wide(mk.label).c_str(), static_cast<wchar_t>(g_cfg.use_key));
        else swprintf(line, 96, L"%ls  %.0f m", wide(mk.label).c_str(), static_cast<double>(d));
        g_overlay.text(x, y, line, true);
        g_overlay.line(x - 0.004f, y + 0.022f, x + 0.004f, y + 0.022f, mk.kind == mp::MarkKind::Use ? RGB(132, 208, 249) : RGB(255, 181, 72));
    }
    if (g_cfg.mission_state) { // the session's mission: while it runs, and for eight seconds after it ends
        const mp::MissionView& m = g_core->mission();
        const bool running = m.state == mp::MissionSt::Running;
        if (running || (m.state != mp::MissionSt::None && now - g_mission_note_us < 8'000'000)) {
            std::wstring line = running ? L"Mission: " : m.state == mp::MissionSt::Passed ? L"Mission passed: " : m.state == mp::MissionSt::Failed ? L"Mission failed: " : L"Mission over: ";
            line += wide(m.name);
            if (running && m.stage) line += L" (part " + std::to_wstring(m.stage + 1) + L")";
            const auto& reps = g_core->replicas();
            if (m.owner == g_core->id()) line += L" - this game's";
            else if (m.owner != mp::kNoLink && m.owner < reps.size() && !reps[m.owner].name.empty()) line += L" - " + wide(reps[m.owner].name) + L"'s game";
            if (running && m.cutscene) line += L" - cutscene";
            g_overlay.text(0.5f, 0.045f, line, true);
            if (!m.goal.empty()) g_overlay.text(0.5f, 0.067f, wide(m.goal), true);
        }
    }
    if (g_cfg.chat) {
        float y = 0.68f;
        const size_t n = g_chat_lines.size();
        const size_t skip = g_typing ? static_cast<size_t>(g_chat_scroll) : 0;
        for (size_t i = 8; i-- > 0;) { // the last eight, oldest first; PageUp shows the ones before
            const size_t back = i + skip;
            if (back >= n || back >= g_chat_at) continue;
            const auto& [line, heard] = g_chat_lines[(g_chat_at - 1 - back) % n];
            if (line.empty() || (!g_typing && now - heard > 15'000'000)) continue;
            g_overlay.text(0.035f, y, line);
            y += 0.022f;
        }
        if (g_typing) {
            const size_t cut = std::min(g_chat_cursor, g_chat_input.size());
            g_overlay.text(0.035f, y, L"> " + g_chat_input.substr(0, cut) + L"|" + g_chat_input.substr(cut) + L"   [Enter / Esc]");
        }
    }
    finish.done = true;
    g_overlay.end();
}

// What a shot heard from another game is to be here beyond a line on the screen: a real
// bullet of its weapon from its shooter's puppet, an explosion where its thing blew up.
// Neither does damage: who is hit is the server's to say.
// Only what was heard a moment ago: what came in while frames stopped (a loading screen) is not
// fired all at once when they start again. Types and weapons another game names are checked.
void do_effects(uint64_t now) {
    int done = 0;
    static std::unordered_map<uint32_t, bool> weapons; // asked of the game once each
    for (const auto& [s, heard] : g_effects) {
        if (heard + 300'000 < now) continue;
        if (++done > 8) break; // a burst of them is cut short, not spread over the next frames
        if (s.kind == mp::ShotKind::Exploded) { native::ADD_EXPLOSION(v3(s.origin), s.aux >= 1 && s.aux <= 67 ? s.aux : 2, 0.0f); continue; }
        if (g_can.weapon_valid) {
            if (weapons.size() > 512) weapons.clear();
            auto w = weapons.find(s.weapon);
            if (w == weapons.end()) w = weapons.emplace(s.weapon, native::IS_WEAPON_VALID(s.weapon)).first;
            if (!w->second) continue;
        }
        const auto it = g_puppets.find(s.shooter);
        if (s.kind != mp::ShotKind::Bullet || it == g_puppets.end() || it->second.gen != s.gen || it->second.dead || !it->second.body.valid() ||
            !native::DOES_ENTITY_EXIST(it->second.body)) continue;
        const mp::Vec3 from = vec(native::GET_ENTITY_COORDS(it->second.body)) + mp::Vec3{0, 0, 0.4f} + s.dir * 0.9f;
        const mp::Vec3 to = from + s.dir * std::max(s.reach_dm / 10.0f - 0.9f, 1.0f);
        if (from.finite() && to.finite()) native::SHOOT_BULLET(v3(from), v3(to), s.weapon, it->second.body);
    }
    g_effects.clear();
}

// The things we threw or launched: each gets a number when first seen, says where it is while
// it moves (one message a turn, 25 a second), and says once how it ended. Looked at every frame,
// so the place it is last seen at is the place it went off at. That it is gone does not say that
// it went off (a grenade can sink or be cleared away): the game is asked whether something
// explodes there.
mp::Vec3 g_late_pos;
uint64_t g_late_us = 0;
void watch_thrown(Entity me, uint64_t now) {
    const Entity latest = native::GET_PROJECTILE_LAUNCHED_BY_PED(me);
    if (latest.valid() && native::DOES_ENTITY_EXIST(latest)) {
        Thrown* place = nullptr;
        bool known = false;
        for (Thrown& t : g_thrown) {
            if (t.pid && t.e == latest) known = true;
            else if (!t.pid && !place) place = &t;
        }
        if (!known && place) {
            if (++g_next_pid == 0) ++g_next_pid;
            *place = Thrown{};
            place->from_us = now; place->e = latest; place->pid = g_next_pid; place->weapon = native::GET_CURRENT_PED_WEAPON(me);
        }
    }
    for (Thrown& t : g_thrown) {
        if (!t.pid) continue;
        if (t.past) { if (!native::DOES_ENTITY_EXIST(t.e)) t = Thrown{}; continue; }
        if (!t.gone_us && native::DOES_ENTITY_EXIST(t.e)) {
            const mp::Vec3 at = vec(native::GET_ENTITY_COORDS(t.e));
            if (!mp::world_pos(at)) continue;
            if (!t.at_us) g_core->launch_projectile(t.pid, at); // said with all that is said of it: where it began
            const float dt = t.at_us ? static_cast<float>(now - t.at_us) * 1e-6f : 0.0f;
            if (dt > 0.001f && dt < 1.0f) t.vel = t.vel * 0.5f + (at - t.pos) * (0.5f / dt);
            if (!t.vel.finite() || t.vel.length() > 290.0f) t.vel = {};
            t.pos = at; t.at_us = now;
        } else if (!t.gone_us) t.gone_us = now;
        if (!t.at_us) { if (t.gone_us) t = Thrown{}; continue; } // gone before it was ever seen anywhere: nobody heard of it
        if (g_can.blast) {
            const float reach = blast_reach(t.vel.length(), t.gone_us ? static_cast<float>(t.gone_us - t.at_us) * 1e-6f : 0.0f);
            if (!native::IS_EXPLOSION_IN_SPHERE(-1, v3(t.pos), reach)) { if (!t.gone_us) t.blast_us = 0; }
            else if (!t.blast_us) t.blast_us = now;
        }
        if (!t.gone_us) continue;
        const Fate end = fate(g_can.blast, t.blast_us, t.gone_us, now);
        if (end == Fate::Watch) continue;
        if (end == Fate::Exploded) { g_blast_us = now; g_blast_pos = t.pos; } // what it hurts in the next moments, it hurt
        static int said = 0;
        if (said < 20) { said++; log("a thing we threw %s", end == Fate::Exploded ? "went off" : end == Fate::Ended ? "is gone, and did not go off" : "is gone: whether it went off is not known");
            log("  it was seen for %.1f s, last %.0f ms before it went, at %.1f m/s, %.1f m from us", static_cast<float>(t.at_us - t.from_us) * 1e-6f, static_cast<float>(t.gone_us - t.at_us) * 1e-3f, t.vel.length(), (t.pos - vec(native::GET_ENTITY_COORDS(me))).length()); }
        if (end == Fate::Ended && g_cfg.trace) { g_late_pos = t.pos; g_late_us = now; } // (does one come later than we look?)
        g_core->send_projectile(t.pid, end == Fate::Exploded ? mp::ShotKind::Exploded : end == Fate::Ended ? mp::ShotKind::Ended : mp::ShotKind::Lost, 0, t.weapon, t.pos, {});
        t = Thrown{};
    }
    if (g_late_us && g_can.blast) {
        if (native::IS_EXPLOSION_IN_SPHERE(-1, v3(g_late_pos), 25.0f)) { log("  an explosion there after all, %.0f ms later (within 25 m)", static_cast<float>(now - g_late_us) * 1e-3f); g_late_us = 0; }
        else if (now - g_late_us > 5'000'000) { log("  no explosion within 25 m of there in 5 s"); g_late_us = 0; }
    }
    if (now < g_next_projectile_us) return;
    const mp::Vec3 where = vec(native::GET_ENTITY_COORDS(me));
    for (size_t i = 0; i < g_thrown.size(); ++i) {
        const size_t at_i = (g_thrown_turn + i) % g_thrown.size();
        Thrown& t = g_thrown[at_i];
        if (!t.pid || t.past || !t.at_us || t.gone_us) continue;
        // One that lies still or sticks to something is said again twice a second: for whoever comes
        // near later, and so that it is not forgotten while it waits to go off.
        const bool rests = t.sent_us && (t.pos - t.sent).length2() < 0.0025f;
        if (rests && now - t.sent_us < 500'000) continue;
        if (!rests && (t.pos - where).length2() > 140.0f * 140.0f && (t.pos - t.sent).length2() > 2.5f * 2.5f) continue; // carried off, too far from us: the server does not hear it
        g_core->send_projectile(t.pid, mp::ShotKind::Flying, 0, t.weapon, t.pos, rests ? mp::Vec3{} : t.vel);
        t.sent = t.pos; t.sent_us = now;
        g_thrown_turn = (at_i + 1) % g_thrown.size();
        g_next_projectile_us = now + 40'000;
        return;
    }
}

// Each world of the session has one mission, kept by the server. This game cannot ask its own story what
// it is doing (this build has no such native that we know), so it goes by what it can see.
// It used to take one script-made thing nearby for two seconds as a mission: that misfired
// every few seconds, because the game's own ambient scripts (shops, gangs, random events,
// scenario cars) make such things too, and the nearest-80 lists they are counted from let
// them drop in and out as the player moves. Now:
//  - a cutscene is strong evidence: one second of it starts a mission;
//  - script-made things are weak evidence: at least kMissionThings of them, without a gap
//    longer than 3 s, for 15 s on end;
//  - it ends after 25 s with neither (failed, if we died near the end).
// Each cutscene that ends is a part done. A server script can say more: it can start, step
// and end missions itself.
constexpr int kMissionThings = 3;
uint64_t g_mission_weak_since_us = 0, g_mission_weak_us = 0, g_mission_cut_since_us = 0;
void mission_watch(bool me_dead, uint64_t now) {
    const mp::MissionView& m = g_core->mission();
    if (g_mission_dirty.exchange(false)) {
        g_mission_note_us = now;
        const char* word = m.state == mp::MissionSt::Running ? "running" : m.state == mp::MissionSt::Passed ? "passed" : m.state == mp::MissionSt::Failed ? "failed" :
                           m.state == mp::MissionSt::Over ? "over" : "none";
        log("the session's mission: %s '%s' part %d%s (%s)%s%s", word, m.name.c_str(), m.stage + 1, m.cutscene ? ", in a cutscene" : "",
            m.owner == g_core->id() ? "this game's" : m.owner == mp::kNoLink ? "the server's" : "another player's", m.goal.empty() ? "" : ": ", m.goal.c_str());
    }
    if (!g_cfg.mission_state || !g_cfg.missions) return;
    const bool cut = g_can.cut && native::IS_CUTSCENE_PLAYING();
    const bool weak = g_shared_mission >= kMissionThings;
    if (weak) { g_mission_weak_us = now; if (!g_mission_weak_since_us) g_mission_weak_since_us = now; }
    else if (g_mission_weak_since_us && now - g_mission_weak_us > 3'000'000) g_mission_weak_since_us = 0; // a gap: start counting again
    if (cut) { if (!g_mission_cut_since_us) g_mission_cut_since_us = now; } else g_mission_cut_since_us = 0;
    const bool strong_now = g_mission_cut_since_us && now - g_mission_cut_since_us >= 1'000'000;
    const bool weak_now = g_mission_weak_since_us && now - g_mission_weak_since_us >= 15'000'000;
    if (cut || weak) g_mission_seen_us = now;
    const bool evidence = g_mission_seen_us && now - g_mission_seen_us < 25'000'000; // what keeps a started one running
    if (!g_mission_mine) {
        const bool other = m.state == mp::MissionSt::Running && m.owner != g_core->id();
        if (!(strong_now || weak_now) || other) return;
        g_mission_mine = true; g_mission_stage = 0; g_mission_died_us = 0; g_was_cut = false;
        log("this game seems to run a mission (%d of its things are about%s): telling the server", g_shared_mission, cut ? ", a cutscene plays" : "");
    }
    if (me_dead) g_mission_died_us = now;
    if (g_was_cut && !cut && g_mission_stage < 255) ++g_mission_stage;
    g_was_cut = cut;
    if (evidence) { g_core->report_mission(mp::MissionSt::Running, g_mission_stage, cut, "Story mission", ""); return; }
    const bool died = g_mission_died_us && now - g_mission_died_us < 15'000'000;
    g_core->report_mission(died ? mp::MissionSt::Failed : mp::MissionSt::Over, g_mission_stage, false, "Story mission", "");
    g_mission_mine = false;
    log("this game's mission seems to have ended%s", died ? " (we died: failed)" : "");
}

// The log is written (and flushed) on the frame: what a server sends is logged five lines a second at most.
bool server_line_ok() {
    static uint64_t window = 0;
    static int lines = 0, dropped = 0;
    const uint64_t now = mp::now_us();
    if (now - window > 1'000'000) {
        if (dropped) log("(%d more lines from the server not logged)", dropped);
        window = now; lines = 0; dropped = 0;
    }
    if (++lines <= 5) return true;
    ++dropped;
    return false;
}

// A new session: a new key pair and nonce. Used at start and whenever the old session is dead.
void new_session(uint64_t now) {
    mp::ClientConfig cc;
    cc.name = g_cfg.name;
    cc.password = g_cfg.password;
    cc.identity = g_cfg.identity;
    cc.server_key = g_cfg.server_key;
    cc.walk_late = g_cfg.walk_late;
    uint64_t nonce = 0;
    mp::random_bytes(&nonce, sizeof nonce);
    g_core = std::make_unique<mp::ClientCore>(cc, nonce, [](const uint8_t* d, size_t n) {
        if (const Address* to = g_server.now()) sendto(g_sock[to->v6], reinterpret_cast<const char*>(d), static_cast<int>(n), 0, reinterpret_cast<const sockaddr*>(to->raw.data()), to->len);
    });
    g_core->set_hit_hook([](uint16_t shooter, uint16_t victim) {
        if (victim == g_core->id() && server_line_ok()) log("hit by player %u", shooter);
        else if (shooter == g_core->id() && server_line_ok()) log("you hit player %u", victim);
    });
    g_core->set_damage_hook([](uint8_t life, int damage) {
        if (!g_cfg.shots || life != g_core->life()) return;
        if (life != g_damage_life) { g_damage_life = life; g_pending_damage = 0; }
        g_pending_damage = std::min(100, g_pending_damage + damage);
    });
    // The keep-alive thread can receive these. It holds the same turn as the frame.
    g_core->set_text_hook([](const std::string& text) {
        if (server_line_ok()) log("server: %s", text.c_str());
        if (g_cfg.chat) { g_chat_lines[g_chat_at++ % g_chat_lines.size()] = {wide(text), mp::now_us()}; if (g_chat_scroll) g_chat_scroll = std::min(g_chat_scroll + 1, static_cast<int>(g_chat_lines.size()) - 8); }
    });
    g_core->set_chat_end_hook([](mp::ChatEnd how, int missed) {
        if (!g_cfg.chat) return;
        if (how == mp::ChatEnd::Sent) {
            if (missed > 0) chat_note((L"(" + std::to_wstring(missed) + (missed == 1 ? L" player was" : L" players were") + L" not sent it: too far behind)"));
            return;
        }
        const wchar_t* why = how == mp::ChatEnd::TooFast ? L"(not sent: too fast)" : how == mp::ChatEnd::Refused ? L"(not sent: refused by the server)" : L"(not sent: no answer from the server)";
        chat_note(why);
    });
    g_core->set_use_hook([](int mark, mp::UseEnd how) {
        const wchar_t* why = how == mp::UseEnd::TooFar ? L"(too far away)" : how == mp::UseEnd::TooSoon ? L"(not yet: wait a moment)"
                           : how == mp::UseEnd::Gone ? L"(that is not here any more)" : how == mp::UseEnd::NotNow ? L"(not now)"
                           : how == mp::UseEnd::Refused ? L"(refused)" : how == mp::UseEnd::NoAnswer ? L"(no answer from the server)" : nullptr;
        if (server_line_ok()) log("use of mark %d: %s", mark, how == mp::UseEnd::Done ? "done" : how == mp::UseEnd::NoAnswer ? "no answer" : "refused");
        if (why && g_cfg.chat) chat_note(why);
    });
    g_core->set_seat_hook([](uint16_t car, uint8_t seat) { g_seat_told = {car, seat, mp::now_us()}; });
    if (g_cfg.visible_shots) g_core->set_shot_hook([](const mp::Shot& s, uint64_t heard) {
        if (s.kind == mp::ShotKind::Flying) { // one place per thing: its latest
            auto* slot = &g_flying[0];
            for (auto& f : g_flying) {
                if (f.second && f.first.shooter == s.shooter && f.first.pid == s.pid) { slot = &f; break; }
                if (f.second < slot->second) slot = &f;
            }
            *slot = {s, heard};
            return;
        }
        if (s.kind != mp::ShotKind::Bullet) { // it ended
            for (auto& f : g_flying) if (f.second && f.first.shooter == s.shooter && f.first.pid == s.pid) f.second = 0;
            if (s.kind != mp::ShotKind::Exploded) return;
            if (g_cfg.explosions && g_can.explode && g_effects.size() < 32) g_effects.emplace_back(s, heard);
        } else if (g_cfg.real_bullets && g_can.bullet && s.weapon && g_effects.size() < 32) {
            g_effects.emplace_back(s, heard); // the game draws its own bullet
            return;
        }
        g_traces[g_trace_at++ % g_traces.size()] = {s, heard};
    });
    g_core->set_mission_hook([](const mp::MissionView&) { g_mission_dirty = true; });
    g_core->set_world_hook([](uint8_t) { // shots, blasts and thrown things heard of, and our own, are of the world we left
        g_traces = {}; g_flying = {}; g_effects.clear();
        for (Thrown& t : g_thrown) t.past = true;
        g_blast_us = 0; g_late_us = 0;
    });
    g_core->set_var_hook([](const std::string& key, const std::string&) {
        if (key == "time" || key == "weather") g_world_dirty = true;
        else if (key == "ev.warp") g_warp_dirty = true;
    });
    g_core->set_harm_hook([](int k, uint8_t gen, uint16_t attacker, int amount, int hp) { g_harms.add(k, gen, attacker, amount, hp); });
    g_core->set_given_hook([](int k, uint8_t gen, uint16_t id, uint16_t holder) { g_given.add(k, gen, id, holder); });
    g_core->set_car_hook([](uint16_t) { g_car_changed = true; });
    g_harms.clear(); g_given.clear(); g_car_changed = false; g_seat_told = {}; g_last = {};
    g_pending_damage = 0; g_was_shooting = false; g_last_fire_us = 0;
    g_traces = {}; g_trace_at = 0; g_flying = {}; g_effects.clear(); g_chat_lines = {}; g_chat_at = 0;
    chat_close(); g_keys = {}; g_t_down = false; g_last_chat_us = 0;
    g_thrown = {}; g_next_projectile_us = 0;
    g_mission_dirty = false; g_mission_mine = false; g_mission_seen_us = g_mission_since_us = g_mission_note_us = 0;
    g_mission_weak_since_us = g_mission_weak_us = g_mission_cut_since_us = 0;
    g_own = {}; g_drive_e = {}; g_drive_us = 0; // ids are a session's
    g_sample_car = {}; g_sample_ped = {}; g_ped_detail = {}; g_next_ped_detail_us = g_next_car_detail_us = 0;
    release_unwanted_models(mp::now_us(), true);
    g_model_asked.clear(); g_spawn_fail.clear(); g_warned_version = false; g_near_us.clear(); g_warp_dirty = false; g_listed = false;
    g_world_dirty = false;
    g_sent_time.clear(); g_sent_weather.clear(); g_applied_time.clear(); g_applied_weather.clear();
    g_next_world_us = 0; g_was_host = false; g_killed = false;
    g_session_start_us = now;
    g_server.begin(now);
    g_retry_at_us = 0;
    g_prev_us = 0; // the first state of a session places us
    g_warned = false;
    for (Mine& m : g_mine) m = Mine{};
}

bool is_probe(Entity e);
bool is_ours(Entity e) {
    if (is_probe(e)) return true;
    for (const auto& [id, pu] : g_puppets)
        if (e == pu.body || e == pu.car || e == pu.driver) return true;
    for (const auto& [sid, l] : g_loose)
        if (e == l.e) return true;
    return false;
}

// The car we last drove and are not in now, as the others are to see it: one entry at the
// index kept for it. The server hears it from every player and from anywhere, so the car
// stays where it was left for those who arrive later too. False: there is none.
bool parked_entry(Entity my_car, uint64_t now, mp::OwnedEntity& o) {
    if (!g_last_car.valid() || g_last_car == my_car || !native::DOES_ENTITY_EXIST(g_last_car)) return false;
    uint64_t model = native::GET_ENTITY_MODEL(g_last_car);
    if (!model) return false;
    if (!(g_parked_sent == g_last_car)) { g_parked_sent = g_last_car; g_parked_gen = static_cast<uint8_t>((g_parked_gen + 1) & 15); g_parked_at_us = 0; }
    Vector3 p = native::GET_ENTITY_COORDS(g_last_car);
    mp::Vec3 pos{p.x, p.y, p.z};
    o = mp::OwnedEntity{};
    o.k = static_cast<uint8_t>(mp::kParkedK); o.gen = g_parked_gen; o.kind = mp::Kind::Vehicle; o.model = model; o.pos = pos;
    o.heading = native::GET_ENTITY_HEADING(g_last_car);
    if (g_parked_at_us) { // it can still roll, or be pushed
        float dt = static_cast<float>(now - g_parked_at_us) * 1e-6f;
        mp::Vec3 v = dt > 0.02f && dt < 1.5f ? (pos - g_parked_pos) * (1.0f / dt) : mp::Vec3{};
        if (v.length() < 80.0f) o.vel = v;
    }
    g_parked_pos = pos; g_parked_at_us = now;
    if (g_cfg.vehicle_details) read_vehicle(g_last_car, native::GET_PED_IN_VEHICLE_SEAT(g_last_car, -1), o.detail, o.look);
    return true;
}

// The time of day and the weather are the host's: its game says them every ten seconds (the
// server tells everyone when they change), the others set theirs to match. What the server
// says wins over what we said ourselves, so a server script can rule the weather for all.
void world_sync(uint64_t now) {
    const bool host = g_core->host();
    if (host != g_was_host) {
        g_was_host = host;
        log(host ? "this game is the session's host: its time and weather are everyone's" : "another player's game is the host: time and weather follow it");
        if (host && g_weather_forced) { native::CLEAR_WEATHER_TYPE_PERSIST(); g_weather_forced = false; } // our own weather runs again
        g_next_world_us = now + 1'000'000;
    }
    if (host && now >= g_next_world_us) {
        g_next_world_us = now + 10'000'000;
        char t[16];
        snprintf(t, sizeof t, "%02d:%02d:%02d", native::GET_CLOCK_HOURS() % 24, native::GET_CLOCK_MINUTES() % 60, native::GET_CLOCK_SECONDS() % 60);
        g_sent_time = t;
        g_core->set_var("time", t);
        if (uint32_t w = native::GET_NEXT_WEATHER_TYPE_HASH_NAME()) {
            char b[16];
            snprintf(b, sizeof b, "%08X", w);
            g_sent_weather = b;
            g_core->set_var("weather", b);
        }
    }
    if (!g_world_dirty.exchange(false)) return;
    const auto& vars = g_core->vars();
    if (auto it = vars.find("time"); it != vars.end() && it->second != g_sent_time && it->second != g_applied_time) {
        int h = -1, m = -1, sec = -1;
        if (sscanf(it->second.c_str(), "%d:%d:%d", &h, &m, &sec) == 3 && h >= 0 && h < 24 && m >= 0 && m < 60 && sec >= 0 && sec < 60) {
            int mine = native::GET_CLOCK_HOURS() * 3600 + native::GET_CLOCK_MINUTES() * 60 + native::GET_CLOCK_SECONDS();
            int off = std::abs(h * 3600 + m * 60 + sec - mine);
            if (std::min(off, 86400 - off) > 120) { // our own clock runs too: only a real difference is set
                native::SET_CLOCK_TIME(h, m, sec);
                if (g_applied_time.empty()) log("time of day set to the session's: %s", it->second.c_str());
            }
        }
        g_applied_time = it->second;
    }
    if (auto it = vars.find("weather"); it != vars.end() && it->second != g_sent_weather && it->second != g_applied_weather) {
        uint32_t w = static_cast<uint32_t>(strtoul(it->second.c_str(), nullptr, 16));
        if (w && !std::binary_search(std::begin(kWeatherHashes), std::end(kWeatherHashes), w)) {
            log("weather 0x%08X from the session is not one of this game's: not set", w);
            w = 0;
        }
        if (w) {
            native::SET_WEATHER_TYPE_NOW_PERSIST(w);
            g_weather_forced = true;
            log("weather set to the session's: 0x%08X", w);
        }
        g_applied_weather = it->second;
    }
}

// Who is at the wheel of a car of ours, for the other games to seat in theirs: the real
// driver's model; when the game does not say, a stand-in while the car moves.
uint64_t driver_model(Entity car, float speed) {
    Entity d = native::GET_PED_IN_VEHICLE_SEAT(car, -1);
    if (d.valid() && native::DOES_ENTITY_EXIST(d) && native::IS_ENTITY_A_PED(d) && !native::IS_PED_A_PLAYER(d))
        if (uint64_t m = native::GET_ENTITY_MODEL(d)) return m;
    return speed > 1.0f ? g_cfg.driver : 0;
}

// What this game tells the others of its world, ten times a second: while it is the street's
// authority (`street`) the nearest pedestrians and vehicles the game itself made; always
// what a mission made (those have their own indices, which the server hears from anyone);
// and the car we left. Each keeps its index for as long as it is listed. A ped that dies
// stays listed, as dead, for ten seconds, so it is seen to fall in the other games too.
void share_world(Entity me, Entity my_car, mp::Vec3 here, uint64_t now, bool street) {
    static Entity found[160];
    int n = 0;
    if (street || g_cfg.missions) {
        n = nearby(native::kNearbyPeds, me, found, 80);
        if (n < 0) n = 0;
        int m = nearby(native::kNearbyVehicles, me, found + n, 80);
        if (m > 0) n += m;
    }
    for (Mine& x : g_mine) x.seen = false;
    struct Seen { Entity e; mp::Kind kind; mp::Vec3 pos; float d2; bool mission; };
    static Seen fresh[160];
    int nf = 0;
    const float r2 = g_cfg.street_radius * g_cfg.street_radius;
    for (int i = 0; i < n; ++i) {
        Entity e = found[i];
        if (e == me || e == my_car || e == g_last_car || is_ours(e) || is_former(e) || !native::DOES_ENTITY_EXIST(e)) continue; // the car we left is shown by the others as ours, parked
        bool ped = native::IS_ENTITY_A_PED(e);
        if (!ped && !native::IS_ENTITY_A_VEHICLE(e)) continue;
        if (ped && (native::IS_PED_A_PLAYER(e) || native::IS_PED_IN_ANY_VEHICLE(e))) continue; // a driver comes with its car
        const bool mission = native::IS_ENTITY_A_MISSION_ENTITY(e);
        if (mission ? !g_cfg.missions : !street) continue;
        const bool dead = ped && native::IS_PED_DEAD_OR_DYING(e);
        Vector3 p = native::GET_ENTITY_COORDS(e);
        mp::Vec3 pos{p.x, p.y, p.z};
        float d2 = (pos - here).length2();
        if (d2 > (mission ? 300.0f * 300.0f : r2)) continue;
        Mine* have = nullptr;
        for (Mine& x : g_mine) if (x.used && x.e == e) { have = &x; break; }
        if (have && have->mission != mission) continue; // a script took it, or let it go: listed anew, among its kind
        if (have) {
            if (dead && !have->dead) { have->dead = true; have->dead_us = now; }
            if (have->dead && now - have->dead_us > 10'000'000) continue; // it has lain long enough
            float dt = static_cast<float>(now - have->at_us) * 1e-6f;
            if (dt > 0.02f && dt < 1.0f) have->vel = (pos - have->pos) * (1.0f / dt);
            have->pos = pos; have->at_us = now; have->seen = true;
            const float h = native::GET_ENTITY_HEADING(e);
            if (dt > 0.02f && dt < 1.0f && std::isfinite(h)) {
                const float w = mp::wrap_angle(h - have->heading) / dt;
                if (std::fabs(w) < 10.0f) have->turn += (w - have->turn) * 0.5f;
            }
            have->heading = h;
        } else if (!dead && nf < 160) {
            fresh[nf++] = {e, ped ? mp::Kind::Ped : mp::Kind::Vehicle, pos, d2, mission};
        }
    }
    for (Mine& x : g_mine) if (x.used && !x.seen) { x.used = false; x.e = Entity{}; }
    std::sort(fresh, fresh + nf, [](const Seen& a, const Seen& b) { return a.d2 < b.d2; });
    const int limit = std::clamp(g_core->max_street(), 0, mp::kMissionK0); // how many street things the server takes
    for (int k = limit; k < mp::kMissionK0; ++k) g_mine[k].used = false;
    for (int i = 0; i < nf; ++i) { // free indices go to the nearest new ones: street life below kMissionK0, a mission's from it up
        const Seen& s = fresh[i];
        const int lo = s.mission ? mp::kMissionK0 : 0, hi = s.mission ? mp::kParkedK : limit;
        int k = lo;
        while (k < hi && g_mine[k].used) ++k;
        if (k >= hi) continue;
        uint64_t model = native::GET_ENTITY_MODEL(s.e);
        if (!model) continue;
        Mine& x = g_mine[k];
        uint8_t gen = static_cast<uint8_t>((x.gen + 1) & 15);
        x = Mine{};
        x.e = s.e; x.used = x.seen = true; x.gen = gen; x.kind = s.kind; x.model = model; x.pos = s.pos; x.at_us = now; x.mission = s.mission;
        x.heading = native::GET_ENTITY_HEADING(s.e);
    }
    mp::OwnedEntity list[mp::kMaxOwned];
    int count = 0, missions = 0;
    for (int k = 0; k < mp::kParkedK; ++k) {
        const Mine& x = g_mine[k];
        if (!x.used) continue;
        mp::OwnedEntity& o = list[count++];
        o = mp::OwnedEntity{};
        o.k = static_cast<uint8_t>(k); o.gen = x.gen; o.kind = x.kind; o.model = x.model;
        o.pos = x.pos; o.vel = x.vel.length() < 80.0f ? x.vel : mp::Vec3{}; o.heading = x.heading;
        o.flags = x.dead ? mp::kFlagDead : 0;
        if (x.kind == mp::Kind::Vehicle) {
            o.model2 = driver_model(x.e, x.vel.length());
            if (g_cfg.vehicle_details) {
                read_vehicle(x.e, native::GET_PED_IN_VEHICLE_SEAT(x.e, -1), o.detail, o.look);
                if (int8_t st = 0; steer_of(x.vel, x.heading, x.turn, st)) { o.detail.known |= mp::kCarSteer; o.detail.steer = st; }
            }
        } else if (!x.dead) {
            if (g_cfg.ped_states) o.detail = read_ped(x.e, false);
            if (g_cfg.npc_damage) { // its health, for the server to keep: what the other games do to it comes off that
                const int hp = native::GET_ENTITY_HEALTH(x.e);
                if (hp > 0) { o.look.known = mp::kLookHealth; o.look.health = static_cast<uint16_t>(std::min<int>(hp, mp::kMaxLookHealth)); }
            }
        }
        if (x.mission) missions++;
    }
    g_shared = count - missions; g_shared_mission = missions;
    if (g_cfg.vehicles && parked_entry(my_car, now, list[count])) count++;
    if (count || g_listed) g_core->send_entities(now, list, count); // an empty list is said once: what was listed is gone
    g_listed = count > 0;
}

// While another player's game populates the street here, ours must not show its own on top:
// new ones are held back every frame, and this removes the ones the game had already made.
// Left alone: ourselves, the car we are in or left, whoever rides with us, what we made for
// the other players, and anything a mission owns.
void clear_street(Entity me, Entity my_car, mp::Vec3 here) {
    static Entity found[160];
    int n = nearby(native::kNearbyPeds, me, found, 80);
    if (n < 0) n = 0;
    int m = nearby(native::kNearbyVehicles, me, found + n, 80);
    if (m > 0) n += m;
    const float r2 = (g_cfg.street_radius + 30.0f) * (g_cfg.street_radius + 30.0f);
    const Entity boarding = g_can.boarding ? native::GET_VEHICLE_PED_IS_ENTERING(me) : Entity{}; // the one we are getting into
    int removed = 0;
    for (int i = 0; i < n; ++i) {
        Entity e = found[i];
        if (e == me || e == my_car || e == g_last_car || (boarding.valid() && e == boarding) || is_ours(e) || is_former(e) || !native::DOES_ENTITY_EXIST(e) || native::IS_ENTITY_A_MISSION_ENTITY(e)) continue;
        bool ped = native::IS_ENTITY_A_PED(e);
        if (!ped && !native::IS_ENTITY_A_VEHICLE(e)) continue;
        if (ped) {
            if (native::IS_PED_A_PLAYER(e)) continue;
            if (native::IS_PED_IN_ANY_VEHICLE(e)) {
                Entity in = native::GET_VEHICLE_PED_IS_USING(e);
                if (in == my_car || in == g_last_car || is_ours(in) || native::IS_ENTITY_A_MISSION_ENTITY(in)) continue;
            }
        }
        Vector3 p = native::GET_ENTITY_COORDS(e);
        if ((mp::Vec3{p.x, p.y, p.z} - here).length2() > r2) continue;
        delete_entity(e);
        removed++;
    }
    static int said = 0;
    if (removed && said < 5) { said++; log("removed %d of this game's own street pedestrians and vehicles", removed); }
}

// What this game can do (mp::Ready), for the server and our own log.
std::string g_ready_said;
uint64_t g_next_ready_us = 0;

mp::Ready readiness() {
    using namespace mp;
    Ready q;
    q.kind = ClientKind::Game;
    q.off = switched_off();
    q.build = game_build();
    const Settings& s = g_cfg;
    auto put = [](uint32_t& bits, uint32_t bit, bool yes) { if (yes) bits |= bit; };
    auto has = [](std::initializer_list<uint64_t> ids) { for (uint64_t id : ids) if (!native_exists(id)) return false; return true; };
    put(q.on, kAblePeds | kAbleLoading, true);
    put(q.on, kAbleCars | kAbleSeats | kAbleEnterExit | kAbleSteering, s.vehicles);
    put(q.on, kAbleWalk, s.walk); put(q.on, kAblePostures, s.ped_states);
    put(q.on, kAbleCarDetails | kAbleWrecks, s.vehicle_details);
    put(q.on, kAbleShots, s.shots); put(q.on, kAbleSight, s.shots); put(q.on, kAbleRays, true); put(q.on, kAbleBullets, s.real_bullets); put(q.on, kAbleExplosions, s.explosions); put(q.on, kAbleThrown, s.visible_shots);
    put(q.on, kAbleChat, s.chat); put(q.on, kAbleControls, s.chat && s.chat_focus); put(q.on, kAbleTags, s.name_tags);
    put(q.on, kAbleStreet, s.street); put(q.on, kAbleMissions, s.missions); put(q.on, kAbleWorld, s.world);

    const bool entities = has({native::kEntityExists, native::kDeleteEntity, 0x6C660BB25792A0F9ull, 0x53E25C7ADC65CCAEull});
    put(q.can, kAblePeds, can_spawn(false) && entities && g_can.visible); put(q.can, kAbleCars, can_spawn(true) && entities && g_can.visible);
    put(q.can, kAbleSeats, has({0x61E3F9C208A4F29Dull})); put(q.can, kAbleEnterExit, g_can.enter && g_can.leave);
    put(q.can, kAbleWalk, has({native::kGoStraight})); put(q.can, kAblePostures, g_can.jump && g_can.climb && g_can.fall && g_can.task_jump && g_can.task_climb);
    put(q.can, kAbleCarDetails, g_can.tyres && g_can.windows); put(q.can, kAbleSteering, g_can.steer); put(q.can, kAbleWrecks, g_can.wreck && g_can.fire && g_can.wreck_show);
    put(q.can, kAbleShots, has({0x32F80E5ECB9E97D7ull})); put(q.can, kAbleSight, g_can_los || g_can_los_coord); put(q.can, kAbleRays, g_can.ray); put(q.can, kAbleBullets, g_can.bullet); put(q.can, kAbleExplosions, g_can.explode);
    put(q.can, kAbleThrown, g_can_track_projectile); put(q.can, kAbleChat, true); put(q.can, kAbleControls, g_can.control); put(q.can, kAbleTags, g_can_project);
    put(q.can, kAbleStreet, g_can.parked && g_can.ambient); put(q.can, kAbleMissions, has({0xB24B442EEC7E6F09ull})); put(q.can, kAbleWorld, has({0x01F6A4A5A6E8B0E5ull}));
    put(q.on, kAbleDying, s.shots); put(q.can, kAbleDying, has({0x742054EA53D89812ull, 0x7736AFC7CCE82124ull}) && !g_death_failed); // (its health can be set, and its death seen)
    put(q.can, kAbleLoading, g_can.loading || g_can.switching || g_can.faded);
    g_able_ever |= q.can;
    q.lost = g_able_ever & ~q.can;
    q.proven = g_proven & q.can;
    q.faults = static_cast<uint16_t>(std::min(faults_total(), 65535));
    q.last_fault = last_fault();
    return q;
}

// Told to the server, and to our own log when it changed.
void report_ready(uint64_t now) {
    g_next_ready_us = now + 1'000'000;
    const mp::Ready q = readiness();
    if (g_core) g_core->report_ready(q);
    char head[160];
    snprintf(head, sizeof head, "ready: game build %u, protocol %d, %u native faults (last 0x%016llX)%s", q.build, mp::kProtocol, q.faults, static_cast<unsigned long long>(q.last_fault), q.off ? ", the plugin is OFF" : "");
    std::string text = head;
    text += "; not in this game: " + mp::able_text(q.on & ~q.can & ~q.lost) + "; lost to faults: " + mp::able_text(q.lost) + "; switched off: " + mp::able_text(mp::kAbleAll & ~q.on) + "; seen to work: " + mp::able_text(q.proven);
    if (text != g_ready_said) { g_ready_said = text; log("%s", text.c_str()); }
}

// What of the natives this game has (and still has: one that faulted three times is dropped).
void probe_natives() {
    g_natives_seen = natives_generation();
    g_can_project = native_exists(0x3374F13934AF2850ull);
    g_can_los = native_exists(native::kLosEntity);
    g_can_los_coord = native_exists(native::kLosCoord);
    g_can_track_projectile = native_exists(0x45C31B9F8782A497ull);
    g_can.cut = native_exists(native::kCutscenePlaying);
    g_can.control = native_exists(native::kSetPlayerControl) && native_exists(native::kPlayerIndex);
    g_can.bone = native_exists(native::kBoneCoords);
    g_can.top = native_exists(native::kModelDimensions);
    g_can.rotation = native_exists(native::kGetRotation) && native_exists(native::kSetRotation);
    g_can.bullet = native_exists(native::kShootBullet);
    g_can.explode = native_exists(native::kAddExplosion); g_can.blast = native_exists(native::kExplosionInSphere);
    g_can.tyres = native_exists(native::kTyreBurst) && native_exists(native::kSetTyreBurst);
    g_can.windows = native_exists(native::kWindowIntact) && native_exists(native::kRemoveWindow);
    g_can.jump = native_exists(native::kPedJumping); g_can.climb = native_exists(native::kPedClimbing);
    g_can.fall = native_exists(native::kPedFalling); g_can.swim = native_exists(native::kPedSwimming);
    g_can.reload = native_exists(native::kPedReloading); g_can.chute = false; // (its native faulted in the game, 2026-12-12, and the game died a second later: not asked)
    g_can.cover = native_exists(native::kIntoCover) && native_exists(native::kAimFromCover);
    g_can.task_jump = native_exists(native::kTaskJump); g_can.task_climb = native_exists(native::kTaskClimb);
    g_can.loading = !g_loading_disbelieved && native_exists(native::kLoadingScreen); g_can.switching = !g_loading_disbelieved && native_exists(native::kPlayerSwitch);
    g_can.time_scale = native_exists(native::kSetTimeScale); g_can.models = native_exists(native::kModelInImage);
    g_can.flee = native_exists(native::kFleeAttributes);
    g_can.parked = native_exists(native::kParkedDensity); g_can.ambient = native_exists(native::kAmbientDensity);
    g_can.trains = native_exists(native::kRandomTrains); g_can.boats = native_exists(native::kRandomBoats); g_can.cops = native_exists(native::kRandomCops);
    g_can.gait = native_exists(native::kPedWalking) && native_exists(native::kPedRunning) && native_exists(native::kPedSprinting);
    g_can.getting_in = native_exists(native::kPedGettingIn);
    g_can.model_kind = native_exists(native::kModelIsPed) && native_exists(native::kModelIsVehicle);
    g_can.weapon_valid = native_exists(native::kWeaponValid);
    g_can.passengers = native_exists(native::kMaxPassengers);
    g_can.release = native_exists(native::kModelRelease);
    g_can.wreck = native_exists(native::kEntityDead); g_can.fire = native_exists(native::kOnFire);
    g_can.wreck_show = native_exists(native::kSetEngineHealth) && native_exists(native::kUndriveable);
    g_can.steer = native_exists(native::kSteerBias);
    g_can.boarding = native_exists(native::kCarEntering) && native_exists(native::kSeatEntering);
    g_can.velocity = native_exists(native::kGetVelocity);
    g_can.engine = native_exists(native::kEngineHealth) && native_exists(native::kSetEngineHealth);
    g_can.visible = native_exists(native::kVisible) && native_exists(native::kSetVisible); g_can.ray = native_exists(native::kRay) && native_exists(native::kRayResult);
    g_can.enter = native_exists(native::kEnterVehicle); g_can.leave = native_exists(native::kLeaveVehicle);
    g_can.player_dead = native_exists(native::kPlayerDead) && native_exists(native::kPlayerIndex);
    g_can.teleport = native_exists(native::kTeleportActive); g_can.faded = native_exists(native::kScreenFadedOut);
}

// What this DLL is, for tools/friend_pack.py to read out of the file: its protocol and the sources it was built from.
#ifndef VMP_SOURCE
#define VMP_SOURCE "unknown"
#endif
extern "C" __declspec(dllexport) constinit const mp::BuildMark vicemp_build("vicemp", VMP_SOURCE);

// Everything this plugin changed in the game, put back: the controls, the weather, the mission
// flag, trains, boats and police, what it made for the others. (Not the connection.) Each is a
// step of its own, what the player needs most first: one that faults does not stop the rest.
void delete_probe();
void undo_controls() { // given back even in a cutscene: nobody is left to do it later
    if (g_control_off && g_can.control)
        for (int i = 0, before; i < 3; ++i) { // (the one thing the player cannot do without: asked again if it faults)
            before = native_faults(native::kSetPlayerControl);
            native::SET_PLAYER_CONTROL(true);
            if (native_faults(native::kSetPlayerControl) == before) { log("the controls are the game's again"); break; }
        }
    g_control_off = false;
}
void undo_world() {
    if (g_weather_forced) { native::CLEAR_WEATHER_TYPE_PERSIST(); g_weather_forced = false; } // the weather is the game's own again
    if (g_mission_flag_set) { native::SET_MISSION_FLAG(0); g_mission_flag_set = false; }       // and so are its missions
    if (g_quiet == 1) { // and its trains, boats and police
        if (g_can.trains) native::SET_RANDOM(native::kRandomTrains, true);
        if (g_can.boats) native::SET_RANDOM(native::kRandomBoats, true);
        if (g_can.cops) native::SET_RANDOM(native::kRandomCops, true);
    }
    g_quiet = -1;
    if (g_scale_forced) { // the speed the game's scripts last asked for (there is no asking what it was before)
        g_scale_forced = false;
        hold_time_scale(false);
        float asked = 1.0f;
        if (time_scale_asked(asked)) { native::SET_TIME_SCALE(asked); if (asked != 1.0f) log("the game runs at the speed its scripts asked for again (%.2f)", static_cast<double>(asked)); }
    }
}
void undo_puppets() {
    delete_probe();
    for (Making& m : g_making) if (m.id >= 0) m.id = -2; // a creation still running: what comes out is deleted
    while (!g_puppets.empty()) remove_puppet(g_puppets.begin()->first);
    for (auto& [sid, l] : g_loose) delete_entity(l.e); // (not the car we sit in: delete_entity leaves it)
    g_loose.clear();
    release_unwanted_models(mp::now_us(), true); // the models asked for them go back too
}
// `going`: the plugin is switching off for good.
void undo_game(bool going = false) {
    if (g_typing) chat_close();
    if (going) attempt(undo_controls, "giving the controls back");
    else chat_focus(false); // the controls are never left off
    attempt(undo_world, "giving the weather and the street back");
    attempt(undo_puppets, "removing the other players");
    attempt([] { g_overlay.hide(); }, "hiding the overlay");
}

// The hook switched the plugin off (a native it stands on faulted, or frames kept faulting):
// called once on the tick thread. Whatever can be undone is; the server is told why and that we left.
bool after_switched_off() { // a creation still under way: what comes out of it is removed
    spawn_finish(mp::now_us());
    return making_any() || spawn_stalled() > 0;
}
void on_switched_off() {
    g_quit = true; // the keep-alive thread stops
    bool turn = false;
    for (int i = 0; i < 100 && !(turn = take()); ++i) Sleep(1); // it gives its turn back at once
    undo_game(true);
    if (turn) {
        if (g_core && g_core->connected()) {
            report_ready(mp::now_us());
            g_core->update(mp::now_us());
            g_core->disconnect();
        }
        give();
    }
}

DWORD WINAPI keepalive(LPVOID) {
    bool said = false;
    while (!g_quit) {
        Sleep(250);
        uint64_t now = mp::now_us();
        if (now - g_frame_us.load() < 1'000'000) { said = false; continue; }
        if (!take()) continue;
        if (g_core && g_core->connected() && now - g_frame_us.load() >= 1'000'000) {
            uint8_t buf[2048];
            for (int i = 0; i < 512; i++) {
                const int n = receive(buf, sizeof buf);
                if (n <= 0) break;
                g_core->on_packet(buf, static_cast<size_t>(n), now);
            }
            if (g_core->connected()) {
                g_core->update(now);
                if (g_last.have) {
                    mp::Detail detail = g_last.detail;
                    detail.ped &= static_cast<uint8_t>(~(mp::kPedAim | mp::kPedCover));
                    detail.yaw = 0; detail.pitch = 0; detail.ped2 = 0; detail.move = 0;
                    detail.on &= static_cast<uint8_t>(~mp::kCarHorn);
                    g_core->send_state(now, g_last.pos, {}, g_last.heading, static_cast<uint8_t>(g_last.flags | (g_cfg.away_state ? mp::kFlagAway : 0)), g_last.meta, detail);
                }
            }
            if (!said) { said = true; log("the game stopped running frames (a loading screen?): keeping the connection"); }
        }
        give();
    }
    return 0;
}

#include "probe.hpp"

// Where everything shown should be against where this game has it. The sums go to the status
// line; with trace=1 each one is a line of vicemp-trace.csv, stamped with the server's clock, so
// the files of two games and of mp-bot --trace can be laid side by side.
struct OffSums { double sum = 0; float worst = 0; uint32_t n = 0, missing = 0; uint16_t worst_id = 0; } g_off;
FILE* g_trace_file = nullptr;
long g_trace_bytes = 0;
uint64_t g_next_trace_us = 0;

void trace_puppets(mp::Vec3 here, uint64_t now) {
    if (now < g_next_trace_us || !g_core->connected() || !g_core->clock_ready()) return;
    g_next_trace_us = now + 200'000;
    if (g_cfg.trace && !g_trace_file && g_trace_bytes == 0) {
        g_trace_bytes = 1;
        g_trace_file = _wfopen((dir_of_module() + L"\\vicemp-trace.csv").c_str(), L"w");
        if (g_trace_file) fputs("server_ms,id,gen,name,kind,state,want_x,want_y,want_z,have_x,have_y,have_z,off_m,want_heading,have_heading,speed,sample_age_ms,horizon_ms,want_car,have_car,want_seat,have_seat,seat_misses,spawn_failures\n", g_trace_file);
    }
    const auto& reps = g_core->replicas();
    for (uint16_t id : g_core->live()) {
        const mp::Replica& r = reps[id];
        if (now - r.updated_local_us > 3'000'000) continue;
        const mp::Vec3 want = g_core->render_pos(r, now);
        const bool ent = mp::is_entity(id);
        if ((want - here).length2() > (ent ? 60.0f * 60.0f : 400.0f * 400.0f)) continue;
        auto it = g_puppets.find(id);
        const bool there = it != g_puppets.end() && it->second.body.valid();
        const auto failed = g_spawn_fail.find(id);
        const int fails = failed == g_spawn_fail.end() ? 0 : failed->second.n;
        const char* state = "shown";
        mp::Vec3 have;
        float have_heading = 0, off = 0;
        int want_seat = -9, have_seat = -9, misses = 0; // -1: the driver's; -9: none
        uint16_t have_car = mp::kNoLink;
        const bool rides = !ent && r.has_meta && (r.sample.flags & mp::kFlagVehicle);
        if (rides) want_seat = static_cast<int>(r.meta.seat) - 1;
        if (!there) {
            state = it == g_puppets.end() ? "not-shown" : making(id) ? "being-made" : fails && now < failed->second.until_us ? "given-up-for-now" : fails ? "failed-trying-again" : "waiting";
            if (it != g_puppets.end()) g_off.missing++;
        } else {
            const Puppet& pu = it->second;
            const Vector3 p = native::GET_ENTITY_COORDS(pu.body);
            have = {p.x, p.y, p.z};
            have_heading = native::GET_ENTITY_HEADING(pu.body);
            off = (have - want).length();
            misses = pu.seat_fails;
            const bool ped = !ent || r.meta.kind == mp::Kind::Ped;
            if (pu.dead) state = "dead";
            else if (pu.enter_us) state = "getting-in";
            else if (pu.leave_us) state = "getting-out";
            else if (pu.seated) state = "seated";
            if (ped && native::IS_PED_IN_ANY_VEHICLE(pu.body)) {
                have_seat = native::GET_SEAT_PED_IS_USING(pu.body);
                const Entity in = native::GET_VEHICLE_PED_IS_USING(pu.body);
                if (in == pu.car) have_car = pu.car_sid;
                else if (in == car_by_sid(r.meta.car)) have_car = r.meta.car;
            }
            if (!pu.dead && off < 1.0e5f) {
                g_off.sum += off; g_off.n++;
                if (off > g_off.worst) { g_off.worst = off; g_off.worst_id = id; }
                if (ped && pu.pace > 0 && !pu.seated && off < 1.0f && r.sample.vel.length() > 1.0f) proven(mp::kAbleWalk);
            }
        }
        if (going_off()) return;
        if (!g_trace_file) continue;
        const auto car_no = [](uint16_t c) { return c == mp::kNoLink ? -1 : static_cast<int>(c); };
        const int64_t age = static_cast<int64_t>(g_core->server_time(now)) - static_cast<int64_t>(r.sample.t_us);
        const int n = fprintf(g_trace_file, "%llu,%u,%u,%s,%s,%s,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.2f,%.1f,%lld,%.0f,%d,%d,%d,%d,%d,%d\n", static_cast<unsigned long long>(g_core->server_time(now) / 1000), id, r.gen,
                              ent ? "" : r.name.c_str(), !ent ? "player" : mp::is_parked(r.meta) ? "parked" : r.meta.kind == mp::Kind::Vehicle ? "car" : "ped", state, want.x, want.y, want.z, have.x, have.y, have.z, off,
                              g_core->render_heading(r, now), have_heading, r.sample.vel.length(), static_cast<long long>(age / 1000), g_core->horizon_of(r) * 1000.0f, rides ? car_no(r.meta.car) : -1, car_no(have_car), want_seat, have_seat, misses, fails);
        if (n > 0) g_trace_bytes += n;
    }
    if (g_trace_file && g_trace_bytes > 100'000'000) { log("vicemp-trace.csv is 100 MB: no more is written"); fclose(g_trace_file); g_trace_file = nullptr; }
}

// How long until we ask again: a full server may have a place in a moment; a name that is taken
// or a script that says no is not likely to change so soon.
int turned_away_s() { return g_core->refusal() == mp::Refusal::Full ? 5 : g_core->refusal() == mp::Refusal::NameInUse ? 10 : 30; }

// One game frame's work. Called with the turn taken.
void frame() {
    uint64_t now = mp::now_us();
    g_frame_us = now;
    // The socket and the first session are made here, on the first frame, not while the DLL
    // loads: starting Winsock under the loader lock can hang the process.
    static bool started = false, ready = false;
    if (!started) {
        started = true;
        if (g_identity_note) log("%s", g_identity_note);
        if (HANDLE t = CreateThread(nullptr, 0, open_socket_thread, nullptr, 0, nullptr)) CloseHandle(t);
        else log("cannot start the thread that opens the connection: staying off");
    }
    if (!ready) {
        if (g_sock_state.load() != 2) return;
        ready = true;
        take_addresses();
        {
            new_session(now);
            probe_natives();
            log("will connect to %s as '%s' (protocol %d; walk=%d vehicles=%d shots=%d street=%d clear_street=%d world=%d restore_position=%d)", g_cfg.server.c_str(),
                g_cfg.name.c_str(), mp::kProtocol, g_cfg.walk, g_cfg.vehicles, g_cfg.shots, g_cfg.street, g_cfg.clear_street, g_cfg.world, g_cfg.restore_position);
            log("missions=%d npc_damage=%d follow_host=%d hold_missions=%d", g_cfg.missions, g_cfg.npc_damage, g_cfg.follow_host, g_cfg.hold_missions);
            log("visible_shots=%d ped_states=%d vehicle_details=%d chat=%d name_tags=%d", g_cfg.visible_shots, g_cfg.ped_states, g_cfg.vehicle_details, g_cfg.chat, g_cfg.name_tags);
            log("away_state=%d marks=%d smooth_vehicles=%d smooth_peds=%d gait=%d quiet_street=%d time_scale=%d harden_puppets=%d check_models=%d frame_budget_ms=%.1f use_key=0x%02X",
                g_cfg.away_state, g_cfg.marks, g_cfg.smooth_vehicles, g_cfg.smooth_peds, g_cfg.gait, g_cfg.quiet_street, g_cfg.time_scale, g_cfg.harden_puppets, g_cfg.check_models,
                static_cast<double>(g_cfg.frame_budget_ms), g_cfg.use_key);
            log("and: loading screen %d, player switch %d, time scale %d, model check %d, flee %d, parked density %d, ambient density %d, trains %d boats %d cops %d, gait %d, getting in %d",
                g_can.loading, g_can.switching, g_can.time_scale, g_can.models, g_can.flee, g_can.parked, g_can.ambient, g_can.trains, g_can.boats, g_can.cops, g_can.gait, g_can.getting_in);
            log("real_bullets=%d explosions=%d ped_tasks=%d mission_state=%d chat_focus=%d chat_key=0x%02X", g_cfg.real_bullets, g_cfg.explosions, g_cfg.ped_tasks, g_cfg.mission_state, g_cfg.chat_focus, g_cfg.chat_key);
            log("this game has: cutscene %d, controls %d, head bone %d, model size %d, rotation %d, bullet %d, explosion %d, tyres %d, windows %d, "
                "jump %d climb %d fall %d swim %d reload %d parachute %d cover %d, jump task %d, climb task %d",
                g_can.cut, g_can.control, g_can.bone, g_can.top, g_can.rotation, g_can.bullet, g_can.explode, g_can.tyres, g_can.windows,
                g_can.jump, g_can.climb, g_can.fall, g_can.swim, g_can.reload, g_can.chute, g_can.cover, g_can.task_jump, g_can.task_climb);
            if (!g_can_project && (g_cfg.visible_shots || g_cfg.name_tags || g_cfg.ped_states)) log("world projection is missing: no tracers, tags or ped indicators");
            log("and: model kinds %d, weapon check %d, seat count %d, explosions seen %d, speed held %d", g_can.model_kind, g_can.weapon_valid, g_can.passengers, g_can.blast, time_scale_hooked());
            if (!g_can.blast) log("this game cannot say whether something exploded: the others see our grenades vanish, not go off");
            log("and: model release %d, enter task %d, leave task %d, player dead %d, teleport %d, faded %d, boarding %d, engine health %d", g_can.release, g_can.enter, g_can.leave, g_can.player_dead, g_can.teleport, g_can.faded, g_can.boarding, g_can.engine);
            if (HANDLE t = CreateThread(nullptr, 0, keepalive, nullptr, 0, nullptr)) CloseHandle(t);
        }
    }
    if (!g_core) return;
    if (g_natives_seen != natives_generation()) { probe_natives(); log("a native was dropped: what this game has was asked again"); }

    take_addresses(); // the server's name may give other addresses now
    // network in (first: after a long frame the server's packets are waiting, it has not gone silent)
    {
        uint8_t buf[2048];
        for (int i = 0; i < 256; i++) {
            const int n = receive(buf, sizeof buf);
            if (n <= 0) break;
            g_core->on_packet(buf, static_cast<size_t>(n), now);
        }
    }

    // A dead session is replaced: the server said goodbye or restarted (5 s of silence), or it was full.
    bool silent = g_core->connected() && now - g_core->last_recv_us() > 5'000'000;
    if (g_core->closed() || silent || g_core->rejected()) {
        if (!g_retry_at_us) {
            const mp::Bye why = g_core->closed() ? g_core->bye() : mp::Bye::Gone;
            if (g_core->rejected()) log("turned away: %s. Trying again in %d s", g_core->refusal_line().c_str(), turned_away_s());
            else log( why == mp::Bye::Kicked ? "kicked by the server's admin: trying again in 65 s"
                : why == mp::Bye::Banned ? "banned by the server's admin: trying again in 10 minutes"
                : why == mp::Bye::Closing ? "the server was stopped: connecting again when it is back" : "lost the server, connecting again");
            undo_game();
            g_was_connected = false;
            g_retry_at_us = now + (g_core->rejected() ? static_cast<uint64_t>(turned_away_s()) * 1'000'000 : why == mp::Bye::Kicked ? 65'000'000 : why == mp::Bye::Banned ? 600'000'000 : 500'000);
        }
        spawn_finish(now);
        if (now < g_retry_at_us) return;
        new_session(now);
    }
    // An address that does not answer is left for the next one the name gives. Each gets a session of
    // its own (a new key, and the server's key looked at anew); a session that runs goes along.
    if (g_server.turn(g_core->connected(), g_core->last_recv_us(), now)) {
        static int said = 0;
        if (said < 20) { ++said; log("%s: trying %s", g_core->connected() ? "the server has gone silent and its name gives another address now"
                                                           : g_core->wrong_server_key() ? "the server at that address has another key than server_key" : "no connection at that address", address_text(g_server.now()).c_str()); }
        if (!g_core->connected()) {
            const uint64_t since = g_session_start_us;
            const bool warned = g_warned, version = g_warned_version;
            new_session(now);
            g_session_start_us = since; g_warned = warned; g_warned_version = version;
        }
    }
    if (g_core->server_protocol() && !g_warned_version) {
        g_warned_version = true;
        log("the server speaks protocol %d and this plugin protocol %d: update the older of the two", g_core->server_protocol(), mp::kProtocol);
    }
    if (!g_core->connected() && !g_warned && now - g_session_start_us > 10'000'000) {
        g_warned = true;
        log(g_core->wrong_server_key() ? "the server's key is not the server_key in vicemp.ini: not connecting"
                                       : "no answer from %s after 10 s: is the server up, the password right, and the server not older than this plugin? Still trying",
            g_cfg.server.c_str());
    }

    g_core->update(now);
    if (g_core->connected() != g_was_connected) {
        g_was_connected = g_core->connected();
        log(g_was_connected ? "connected to %s as player %u" : "disconnected from %s", g_cfg.server.c_str(), g_core->id());
    }
    spawn_finish(now);
    if (!g_core->connected()) return;

    if (going_off()) return; // a native it stands on faulted just now: what it read may be zeros
    // --- the local player out, 60 times a second at most ---
    Entity me = native::PLAYER_PED_ID();
    if (!me.valid()) { // between two of the game's worlds (a load, a switch): the server is told we are away, from where we last were
        g_overlay.hide();
        if (g_last.have && now >= g_next_away_us) {
            g_next_away_us = now + 250'000;
            mp::Detail detail = g_last.detail;
            detail.ped &= static_cast<uint8_t>(~(mp::kPedAim | mp::kPedCover));
            detail.yaw = 0; detail.pitch = 0; detail.ped2 = 0; detail.move = 0;
            detail.on &= static_cast<uint8_t>(~mp::kCarHorn);
            g_core->send_state(now, g_last.pos, {}, g_last.heading, static_cast<uint8_t>(g_last.flags | (g_cfg.away_state ? mp::kFlagAway : 0)), g_last.meta, detail);
        }
        return;
    }
    // The game says it is loading, or switching character: away as well. (A game that says
    // so for two minutes on end while we play is not believed again.)
    bool away = false;
    if (g_cfg.away_state) {
        static uint64_t since = 0, flips_from = 0;
        static bool was = false, seen_playing = false;
        static int flips = 0;
        const bool raw = (g_can.loading && native::GET_IS_LOADING_SCREEN_ACTIVE()) || (g_can.switching && native::IS_PLAYER_SWITCH_IN_PROGRESS());
        if (!raw) { since = 0; seen_playing = true; }
        else if (!since) since = now;
        // Believed once it has also said "not loading", when it has held for half a second,
        // and not from a game that says so for two minutes on end or flips all the time.
        away = raw && seen_playing && now - since >= 500'000;
        if (away && now - since > 120'000'000) {
            log("the game has said 'loading' for two minutes: not believed any more");
            g_can.loading = g_can.switching = false; g_loading_disbelieved = true; away = false;
        }
        if (away != was) {
            if (now - flips_from > 60'000'000) { flips_from = now; flips = 0; }
            if (++flips > 12) { log("the game's 'loading' flips all the time: not believed any more"); g_can.loading = g_can.switching = false; g_loading_disbelieved = true; away = false; }
        }
        if (away != was) { was = away; log(away ? "loading: the server holds our place" : "back from loading"); }
    }
    if (g_cfg.time_scale && g_can.time_scale) { // one clock for everyone: no slow motion
        hold_time_scale(true);
        native::SET_TIME_SCALE(1.0f);
        g_scale_forced = true;
    } else if (g_scale_forced) { hold_time_scale(false); g_scale_forced = false; } // (it faulted too often: the game's scripts have it back)
    if (g_cfg.check_models && g_can.models) { // once: does this game's own answer make sense?
        static bool asked = false;
        if (!asked) {
            asked = true;
            g_models_trusted = native::IS_MODEL_IN_CDIMAGE(native::GET_ENTITY_MODEL(me)) && !native::IS_MODEL_IN_CDIMAGE(0x1234567890ABCDEFull);
            log(g_models_trusted ? "models are checked against this game before they are asked for" : "this game's model check gives no sense: models are not checked");
        }
    }
    if (g_cfg.check_models && g_can.model_kind) { // and does it tell a ped from a vehicle (our own model is a ped)?
        static bool asked = false;
        if (!asked) {
            asked = true;
            const uint64_t mine = native::GET_ENTITY_MODEL(me);
            g_kinds_trusted = mine && native::IS_MODEL_A_PED(mine) && !native::IS_MODEL_A_VEHICLE(mine);
            log(g_kinds_trusted ? "a model another game names is made only as its own kind (ped or vehicle)" : "this game's ped/vehicle model check gives no sense: not used");
        }
    }
    if (g_world != g_core->world()) {
        log("the server put us in world %u (was %u)", g_core->world(), g_world);
        g_world = g_core->world();
    }
    chat_input(now);
    // Once per run of the game: back to where the server's saved world last saw this name.
    static bool placed = false;
    if (!placed) {
        placed = true;
        if (g_cfg.restore_position && g_core->has_spawn() && !native::IS_PED_IN_ANY_VEHICLE(me)) {
            mp::Vec3 sp = g_core->spawn_pos();
            native::SET_ENTITY_COORDS_NO_OFFSET(me, v3(sp));
            native::SET_ENTITY_HEADING(me, g_core->spawn_heading());
            log("placed where the server last saw '%s': %.1f %.1f %.1f", g_cfg.name.c_str(), sp.x, sp.y, sp.z);
        }
    }
    const bool me_dead = native::IS_PED_DEAD_OR_DYING(me);
    static Entity was_me;
    if (me_dead || !(was_me == me) || (g_can.switching && native::IS_PLAYER_SWITCH_IN_PROGRESS())) g_own_trip_us = now;
    was_me = me;
    if (g_cfg.world) world_sync(now);
    // The car we sit in is known whatever is switched off (it must never be taken for street
    // traffic or removed); `vehicles` only decides whether the others are told of it.
    Entity my_car;
    if (native::IS_PED_IN_ANY_VEHICLE(me)) {
        my_car = native::GET_VEHICLE_PED_IS_USING(me);
        if (my_car == me) my_car = Entity{};
    }
    g_my_car = my_car; g_me = me;
    const bool at_wheel = my_car.valid() && native::GET_PED_IN_VEHICLE_SEAT(my_car, -1) == me;
    g_at_wheel = at_wheel;
    // Protocol 11: the server gave us the car we drive (one that stood, or another game's street
    // car we took): it is ours now, under its id, and no longer anybody's puppet.
    if (g_car_changed) { g_car_changed = false; take_granted(g_core->my_car(), my_car, at_wheel); }
    // A street car of ours another player took: theirs now, waiting under its id for their puppet.
    follow_seat(me, my_car, at_wheel, now);
    g_given.take([&](int k, const GivenIn& g) { give_away(k, g, me, my_car, now); });
    // Whose the car we sit in is, as this game holds it: a car that stands, or another game's
    // street car we are at the wheel of (`held` its id: "I drive it now"), a player's puppet's
    // (`host` that player), or neither: then it is our own.
    uint16_t held = mp::kNoLink, host = mp::kNoLink;
    if (my_car.valid()) {
        const auto& cars = g_core->replicas();
        auto street_car = [&](uint16_t id) {
            if (id >= cars.size() || !cars[id].valid || !cars[id].has_meta) return false;
            const mp::Meta& m = cars[id].meta;
            return m.kind == mp::Kind::Vehicle && m.owner != mp::kNoLink && !mp::is_parked(m); // (of its mission too)
        };
        for (const auto& [id, pu] : g_puppets) {
            if (mp::is_entity(id) ? pu.body == my_car && (pu.stands || street_car(id)) : pu.car == my_car) { (mp::is_entity(id) ? held : host) = id; break; }
        }
        if (auto it = std::find_if(g_loose.begin(), g_loose.end(), [&](const auto& l) { return l.second.e == my_car; }); it != g_loose.end()) {
            if (at_wheel) held = it->first; // let go a moment ago, and we are at its wheel: ours, once the server agrees
        }
        if (held == mp::kNoLink && host == mp::kNoLink && at_wheel && !(g_last_car == my_car)) {
            if (g_last_car.valid()) former(g_last_car, false, now);
            g_last_car = my_car;
        }
        if (at_wheel && held != mp::kNoLink) yield_wheel(me, my_car, held, now);
    } else if (g_last_car.valid() && !native::DOES_ENTITY_EXIST(g_last_car)) g_last_car = Entity{};
    if (g_own.e.valid() && !(g_own.e == g_last_car)) g_own = {}; // the car that id was for is not ours any more
    // The id the server has for our own car is known a second into driving it (the answer
    // to the first state from its wheel is back by then); it is said again when we get back in.
    const bool own_drive = at_wheel && held == mp::kNoLink && host == mp::kNoLink;
    if (!own_drive) g_drive_e = Entity{};
    else if (!(g_drive_e == my_car)) { g_drive_e = my_car; g_drive_us = now; }
    else if (now - g_drive_us > 1'000'000 && mp::is_entity(g_core->my_car())) g_own = {my_car, g_core->my_car()};
    for (auto it = g_loose.begin(); it != g_loose.end();) { // a car nobody showed again goes; one we drive is ours
        if (it->second.e == my_car && at_wheel && g_core->my_car() == it->first) { native::SET_ENTITY_INVINCIBLE(my_car, 0); former(my_car, true, now); it = g_loose.erase(it); }
        else if (it->second.e == my_car) { it->second.until_us = now + 2'000'000; ++it; } // we ride in it: kept while we do, and a moment after
        else if (now >= it->second.until_us) { delete_entity(it->second.e); it = g_loose.erase(it); }
        else ++it;
    }
    std::erase_if(g_former, [&](Former& f) {
        if (!native::DOES_ENTITY_EXIST(f.e)) return true;
        if (f.e == my_car || f.e == g_last_car) { f.until_us = now + 20'000'000; return false; } // in our hands (again)
        if (is_ours(f.e)) return true; // another holder has it
        if (now < f.until_us) return false;
        if (f.held) { Entity e = f.e; native::SET_ENTITY_AS_NO_LONGER_NEEDED(&e); }
        return true;
    });
    Entity where = my_car.valid() ? my_car : me; // in a car, the car is what moves
    // From our feet into a car, or out, or as someone else: the two are a metre or more apart, and that is no speed.
    static Entity measured;
    const bool other_thing = !(measured == where);
    measured = where;
    Vector3 p = native::GET_ENTITY_COORDS(where);
    float heading = native::GET_ENTITY_HEADING(where);
    mp::Vec3 pos{p.x, p.y, p.z};
    // The mission of the world we are in moved the player whose game runs it (a cutscene's end, a
    // scripted trip), be it the session's host or not: whoever was with it a moment ago goes along. As its passenger we are carried there anyway.
    if (g_warp_dirty.exchange(false) && g_cfg.follow_host && !me_dead) {
        const auto& vars = g_core->vars();
        // A signal: told once to those who are here now, never kept, and good only for the mission it was said in.
        auto it = vars.find("ev.warp");
        float x = 0, y = 0, z = 0;
        int n = 0, who = -1, serial = 0;
        const mp::MissionView& m = g_core->mission();
        if (it != vars.end() && sscanf(it->second.c_str(), "%f %f %f %d %d %d", &x, &y, &z, &n, &who, &serial) == 6 && std::isfinite(x) && std::isfinite(y) && std::isfinite(z) &&
            std::fabs(x) < mp::kWorldXY && std::fabs(y) < mp::kWorldXY && std::fabs(z) < mp::kWorldZ && who < mp::kEntityBase && follows_mission(m, g_core->id(), who, serial)) {
            auto was = g_near_us.find(static_cast<uint16_t>(who));
            const bool driving = my_car.valid() && native::GET_PED_IN_VEHICLE_SEAT(my_car, -1) == me;
            mp::Vec3 to{x + 2.0f, y + 2.0f, z + 0.5f};
            if (was != g_near_us.end() && now - was->second < 5'000'000 && (to - pos).length2() > 100.0f * 100.0f && (!my_car.valid() || driving)) {
                native::SET_ENTITY_COORDS_NO_OFFSET(where, v3(to));
                pos = to; g_prev_us = 0;
                log("followed player %d, whose mission it is, to %.1f %.1f %.1f", who, x, y, z);
            }
        }
    }
    if (g_prev_us && other_thing && (pos - g_prev_pos).length2() < 15.0f * 15.0f) {
        g_car_turn = 0; // (its speed goes on as it was)
    } else if (g_prev_us && now > g_prev_us) {
        float dt = static_cast<float>(now - g_prev_us) * 1e-6f;
        mp::Vec3 v = (pos - g_prev_pos) * (1.0f / dt);
        if (v.length() > 150.0f) { v = {}; g_vel = {}; g_jumped = true; g_car_turn = 0; } // a teleport or a load, not motion
        g_vel = g_vel + (v - g_vel) * 0.5f;                               // one frame's difference is noisy
        // In a vehicle the game's own number is the exact one: taken as long as it is of that size and way.
        if (g_can.velocity && my_car.valid()) {
            const mp::Vec3 said = vec(native::GET_ENTITY_VELOCITY(my_car));
            if (std::isfinite(said.length2()) && (said - g_vel).length() < 2.0f + g_vel.length() * 0.4f) g_vel = said;
        }
        const float w = mp::wrap_angle(heading - g_prev_heading) / dt;
        if (dt > 0.001f && std::isfinite(w) && std::fabs(w) < 10.0f) g_car_turn += (w - g_car_turn) * 0.3f;
    } else {
        g_jumped = true; // the first state places us
    }
    g_prev_pos = pos;
    g_prev_heading = heading;
    g_prev_us = now;
    if (now >= g_next_send_us) {
        g_next_send_us = now + 16'000;
        mp::Meta meta;
        if (me_dead) { g_ped_detail = {}; g_sample_ped = {}; }
        else if (g_cfg.ped_states && (g_sample_ped != me || now >= g_next_ped_detail_us)) {
            g_ped_detail = read_ped(me, true);
            g_next_ped_detail_us = now + 100'000; g_sample_ped = me;
        }
        mp::Detail detail = g_ped_detail;
        meta.model = native::GET_ENTITY_MODEL(me);
        uint8_t flags = static_cast<uint8_t>((g_jumped ? mp::kFlagTeleport : 0) | (me_dead ? mp::kFlagDead : 0) | (away ? mp::kFlagAway : 0)); // dead here is dead for everyone
        if (g_cfg.vehicles && my_car.valid()) {
            flags |= mp::kFlagVehicle;
            meta.model2 = native::GET_ENTITY_MODEL(my_car);
            // Which seat (on the wire: 0 the driver's, 1 the front passenger's, ...).
            int seat = native::GET_SEAT_PED_IS_USING(me);
            meta.seat = static_cast<uint8_t>(seat >= -1 && seat <= 14 ? seat + 1 : 0);
            // The car has one id on the server, whoever holds it. At the wheel (seat 0) of a
            // car that stands here, or of one a player's puppet has left: "I drive it now",
            // and it becomes ours under its id. In a car whose player is at its wheel, or not
            // at the wheel of any of these: we ride in it. Our own car: its id, once known.
            const auto& reps = g_core->replicas();
            if (at_wheel) meta.seat = 0; // measured in game by Kerosene: trusted over the seat number
            if (held != mp::kNoLink) meta.car = held;
            else if (host != mp::kNoLink) {
                const Puppet& theirs = g_puppets[host];
                const bool owner_in = host < reps.size() && reps[host].valid && (reps[host].sample.flags & mp::kFlagVehicle) && reps[host].meta.seat == 0 &&
                                      reps[host].meta.car == theirs.car_sid;
                if (owner_in && meta.seat == 0) meta.seat = 1; // while that player is in it the wheel is theirs, whatever the game says our seat is
                meta.car = theirs.car_sid;
            } else if (g_own.e == my_car) meta.car = g_own.sid;
            if (meta.seat && g_can.passengers) meta.room = static_cast<uint8_t>(std::clamp(native::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(my_car), 0, 15)); // the server gives out no seat past it
        } else if (g_cfg.vehicles && !me_dead && g_can.boarding && (g_ped_detail.move & mp::kMoveEnter)) {
            // On its way into a car: the others see it walk there and open the door now, not when it sits.
            const int seat = native::GET_SEAT_PED_IS_TRYING_TO_ENTER(me);
            meta.car = seat >= -1 && seat <= 14 ? sid_of(native::GET_VEHICLE_PED_IS_ENTERING(me)) : mp::kNoLink;
            if (meta.car != mp::kNoLink) meta.seat = static_cast<uint8_t>(seat + 1);
        }
        if (g_cfg.vehicles && g_cfg.vehicle_details && my_car.valid() && meta.seat == 0 &&
            native::GET_PED_IN_VEHICLE_SEAT(my_car, -1) == me) {
            if (my_car != g_sample_car || now >= g_next_car_detail_us) {
                g_car_detail = {}; g_car_look = {};
                read_vehicle(my_car, me, g_car_detail, g_car_look);
                g_sample_car = my_car; g_next_car_detail_us = now + 100'000;
            }
            detail.known = g_car_detail.known; detail.on = g_car_detail.on; detail.open = g_car_detail.open;
            detail.tilt_pitch = g_car_detail.tilt_pitch; detail.tilt_roll = g_car_detail.tilt_roll;
            if (int8_t st = 0; steer_of(g_vel, heading, g_car_turn, st)) { detail.known |= mp::kCarSteer; detail.steer = st; }
            meta.look = g_car_look;
        } else g_sample_car = {};
        if (going_off()) return; // a native it stands on faulted just now: what it read may be zeros
        g_core->send_state(now, pos, g_vel, heading, flags, meta, detail);
        // Where our mission took us, for those who were with us. (Not where we came to after dying, nor
        // where another of the game's characters is.)
        const mp::MissionView& m = g_core->mission();
        if (g_jumped && g_cfg.missions && leads_mission(m, g_core->id()) && now - g_own_trip_us > 15'000'000) {
            char w[96];
            const int serial = m.serial;
            snprintf(w, sizeof w, "%.1f %.1f %.1f %d %u %d", pos.x, pos.y, pos.z, ++g_warp_n & 0xFFFF, g_core->id(), serial);
            g_core->set_var("ev.warp", w);
        }
        g_last = {true, pos, heading, static_cast<uint8_t>(flags & ~(mp::kFlagTeleport | mp::kFlagAway)), meta, detail};
        g_jumped = false;
    }

    if (going_off()) return; // a native it stands on faulted just now: what it read may be zeros
    // --- shots out, hits in ---
    if (g_cfg.shots) {
        bool shooting = !me_dead && native::IS_PED_SHOOTING(me);
        if (shooting) proven(mp::kAbleShots);
        if (shooting && (!g_was_shooting || now - g_last_fire_us > 100'000)) { // one per trigger pull, ten a second while held
            g_last_fire_us = now;
            uint32_t weapon = native::GET_CURRENT_PED_WEAPON(me);
            if (!weapon || (!native::IS_PROJECTILE_WEAPON(weapon) && !native::IS_THROWABLE_WEAPON(weapon))) {
                const mp::Vec3 f = aim_direction(me, true);
                const mp::Vec3 at = vec(native::GET_ENTITY_COORDS(me));
                if (mp::world_pos(at) && f.finite()) {
                    const mp::Vec3 from = at + f * 0.6f + mp::Vec3{0, 0, 0.4f};
                    bool wall = false;
                    const float reach = bullet_reach(my_car.valid() ? my_car : me, from, f, wall);
                    g_core->send_fire(now, from, f, reach, weapon, wall);
                    g_bullet_us = now; // the server heard of this one
                }
            }
        }
        g_was_shooting = shooting;
        if (g_damage_life != g_core->life() || g_core->dead() || me_dead) g_pending_damage = 0;
        if (g_pending_damage > 0) {
            int hp = native::GET_ENTITY_HEALTH(me);
            g_hp_whole = std::max(g_hp_whole, hp);
            native::SET_ENTITY_HEALTH(me, hp > g_pending_damage ? hp - g_pending_damage : 0);
            g_pending_damage = 0;
        }
        // Health is the server's: when it says we are dead, we are, once per death. (Our own
        // game can show us alive again before the server does: it is not killed twice.)
        if (me_dead && g_killed) { g_death_seen = true; g_death_failed = false; }
        if (!g_core->dead()) {
            if (g_killed && !g_death_seen && !me_dead && g_hp_whole > 0) { // brought back without having died: whole here too
                native::SET_ENTITY_HEALTH(me, g_hp_whole);
                log("the server brought you back; this game had not let you die");
            }
            g_killed = false;
        } else if (!g_killed || g_killed_life != g_core->life()) {
            g_killed = true; g_killed_life = g_core->life();
            g_death_seen = me_dead; g_death_tries = 0; g_next_death_us = now;
            if (!me_dead) log("the server says you are dead");
        }
        if (g_killed && !g_death_seen && now >= g_next_death_us) { // five times, a second apart
            g_next_death_us = now + 1'000'000;
            if (g_death_tries < 5) { ++g_death_tries; native::SET_ENTITY_HEALTH(me, 0); }
            else if (!g_death_failed) { g_death_failed = true; g_next_ready_us = 0; log("this game does not let its player die: the server is told"); }
        }
    }

    if (g_cfg.shots && g_cfg.visible_shots && g_can_track_projectile) watch_thrown(me, now);
    if (!g_effects.empty()) do_effects(now);
    mission_watch(me_dead, now);

    // --- what the other games did to peds of ours: done to the real ones ---
    g_harms.take([&](int k, const HarmIn& h) {
        if (!g_cfg.npc_damage || k >= mp::kParkedK) return;
        Mine& x = g_mine[k];
        if (!x.used || x.gen != h.gen || x.kind != mp::Kind::Ped || x.dead || !native::DOES_ENTITY_EXIST(x.e)) return;
        int hp = native::GET_ENTITY_HEALTH(x.e);
        // The server keeps its health and says what is left (hp); a server that was never told it says only what was taken.
        const int left = h.hp >= 0 ? std::min(hp, h.hp) : hp - h.amount;
        const bool kill = h.kill || left <= 0;
        native::SET_ENTITY_HEALTH(x.e, kill ? 0 : left);
        if (kill) { x.dead = true; x.dead_us = now; }
        static int said = 0;
        if (said < 20) { said++; log("player %u %s a %s of this game (health %d)", h.attacker, kill ? "killed" : "hurt", x.mission ? "mission actor" : "pedestrian", kill ? 0 : left); }
    });
    // --- while another's mission runs in our world, this game's own story is asked to start none ---
    if (g_cfg.hold_missions) {
        const bool guest = holds_story(g_core->mission(), g_core->id());
        if (guest && now >= g_next_hold_us) {
            g_next_hold_us = now + 1'000'000;
            if (!g_mission_flag_set) log("hold_missions: telling this game a mission is running while another's runs here");
            native::SET_MISSION_FLAG(1); g_mission_flag_set = true;
        } else if (!guest && g_mission_flag_set) { if (!g_mission_mine) native::SET_MISSION_FLAG(0); g_mission_flag_set = false; } // (one of our own story's: the flag is its own again)
    }

    if (going_off()) return; // a native it stands on faulted just now: what it read may be zeros
    // --- the street: ours out, or the others' in place of ours ---
    const bool authority = g_core->authority();
    // Ours is held back only where another game really fills it: one that cannot share its street,
    // alone or beside a client without a game, keeps its own to itself.
    const bool theirs = !authority && g_core->street_elsewhere();
    static int told_street = -1;
    if (const int is = authority ? 0 : theirs ? 1 : 2; told_street != is) {
        told_street = is;
        log(is == 0 ? "this game populates the street here" : is == 1 ? "another player's game populates the street here: ours is held back" : "nobody's game shares a street here: ours stays, for us alone");
    }
    if (authority != g_was_authority) {
        g_was_authority = authority;
        for (int k = 0; k < mp::kMissionK0; ++k) { Mine& m = g_mine[k]; uint8_t gen = m.gen; m = Mine{}; m.gen = gen; } // a mission's things stay listed
    }
    if (g_cfg.street && g_cfg.quiet_street) { // what else this game would put on a street that is another's
        if (g_quiet != int(theirs)) {
            g_quiet = int(theirs);
            if (g_can.trains) native::SET_RANDOM(native::kRandomTrains, !theirs);
            if (g_can.boats) native::SET_RANDOM(native::kRandomBoats, !theirs);
            if (g_can.cops) native::SET_RANDOM(native::kRandomCops, !theirs);
        }
        if (theirs) {
            if (g_can.parked) native::SET_DENSITY_THIS_FRAME(native::kParkedDensity, 0.0f);
            if (g_can.ambient) native::SET_DENSITY_THIS_FRAME(native::kAmbientDensity, 0.0f);
        }
    }
    if (g_cfg.street && theirs) {
        native::NO_STREET_POPULATION_THIS_FRAME();
        if (g_cfg.clear_street && now >= g_next_clear_us) { g_next_clear_us = now + 1'000'000; clear_street(me, my_car, pos); }
    }
    if ((g_cfg.street || g_cfg.missions || g_cfg.vehicles) && now >= g_next_street_us) {
        g_next_street_us = now + 100'000;
        share_world(me, my_car, pos, now, g_cfg.street && authority);
    }

    if (going_off()) return; // a native it stands on faulted just now: what it read may be zeros
    // --- the others in ---
    g_here = pos;
    const auto& reps = g_core->replicas();
    static std::vector<uint16_t> gone;
    gone.clear();
    for (const auto& [id, pu] : g_puppets)
        if (id >= reps.size() || !reps[id].valid || reps[id].gen != pu.gen || now - reps[id].updated_local_us > 3'000'000) gone.push_back(id);
    for (uint16_t id : gone) remove_puppet(id, now); // a car among them may be shown again at once, under its id, by another holder
    int players = 0, street = 0;
    size_t entity_puppets = 0;
    for (const auto& [id, pu] : g_puppets) if (mp::is_entity(id)) ++entity_puppets;
    for (uint16_t id : g_core->live()) {
        const mp::Replica& r = reps[id];
        if (now - r.updated_local_us > 3'000'000) continue;
        const bool ent = mp::is_entity(id), parked = ent && r.has_meta && mp::is_parked(r.meta), mission = ent && r.has_meta && mp::is_mission(r.meta);
        // (What a server script put there has no owner: shown whatever is switched off, and it is no street life.)
        const bool placed = ent && r.has_meta && !parked && r.meta.owner == mp::kNoLink;
        if (ent && (!r.has_meta || !(placed || (parked ? g_cfg.vehicles : mission ? g_cfg.missions : g_cfg.street)))) continue;
        mp::Vec3 at = g_core->render_pos(r, now);
        // Street life is shown as far as this game has the time for (frame_budget_ms): players, missions and standing cars always.
        if (ent && !parked && !mission && !placed) {
            const float d2 = (at - pos).length2(), out = g_show_radius + 15.0f;
            if (d2 > out * out) { if (g_puppets.count(id)) remove_puppet(id, now); continue; }
            if (d2 > g_show_radius * g_show_radius && !g_puppets.count(id)) continue;
        }
        // The authority's own game fills the street around it: another game's street life is
        // shown only beyond that, where two streets meet. (A parked car is no street life.)
        if (!ent && (at - pos).length2() < 60.0f * 60.0f) g_near_us[id] = now; // with us: we follow it if its mission moves it
        if (ent && !parked && !mission && !placed && authority) {
            float d2 = (at - pos).length2(), in = g_cfg.street_radius - 10.0f; // 10 m apart, so one at the edge is not made and removed over and over
            if (d2 < in * in) { remove_puppet(id); continue; }
            if (d2 < g_cfg.street_radius * g_cfg.street_radius && !g_puppets.count(id)) continue;
        }
        // However many things a server lists, this game holds up a bounded number, none of them far off.
        const bool have = g_puppets.count(id) != 0;
        const bool is_car = ent && r.meta.kind == mp::Kind::Vehicle;
        if ((ent && (at - pos).length2() > kMaxEntityShow * kMaxEntityShow) || (is_car && !r.meta.model)) { // (a car is never made from a ped's model)
            if (have) remove_puppet(id, now);
            continue;
        }
        if (!have) {
            if (ent && entity_puppets >= kMaxEntityPuppets) { // full: the farthest of the street goes for what is nearer, or matters more
                const bool street_life = !parked && !mission && !placed;
                uint16_t far_id = mp::kNoLink;
                float far2 = street_life ? (at - pos).length() + 20.0f : 0.0f;
                far2 *= far2;
                for (const auto& [other, opu] : g_puppets) {
                    if (!mp::is_entity(other) || other >= reps.size() || opu.stands) continue;
                    const mp::Replica& o = reps[other];
                    if (!o.valid || !o.has_meta || mp::is_mission(o.meta) || o.meta.owner == mp::kNoLink) continue;
                    if (const float d2 = (o.sample.pos - pos).length2(); d2 > far2) { far2 = d2; far_id = other; }
                }
                if (far_id == mp::kNoLink) continue;
                remove_puppet(far_id, now);
                --entity_puppets;
            } else if (!ent && g_puppets.size() >= kMaxPuppets) continue;
            if (ent) ++entity_puppets;
        }
        float h = g_core->render_heading(r, now);
        const bool fresh = now - r.updated_local_us < 400'000; // older: its velocity is not to be trusted
        Puppet& pu = g_puppets[id];
        pu.gen = r.gen; pu.stands = parked;
        uint64_t model = r.has_meta && r.meta.model ? r.meta.model : g_cfg.model;
        if (pu.body.valid() && (!native::DOES_ENTITY_EXIST(pu.body) || pu.body_model != model)) { delete_entity(pu.driver); delete_entity(pu.body); } // the game removed it, or it is someone else now
        // A car that stands may be here already, held under its id by whoever drove it last.
        if (parked && !pu.body.valid()) {
            pu.body = adopt_car(id, model, id, true); // (also the one we ride in: it is that car)
            if (!pu.body.valid()) {
                if (Entity e = own_double(model, at); e.valid()) {
                    drop_former(e);
                    if (g_last_car == e) g_last_car = Entity{};
                    native::SET_ENTITY_AS_MISSION_ENTITY(e);
                    if (!(e == my_car)) native::SET_ENTITY_INVINCIBLE(e, 1); // (at its wheel it is "a car that stood and we drive now": the server gives it to us)
                    pu.body = e;
                    static int said = 0;
                    if (said < 10) { said++; log("car %u is one this game has already", id); }
                }
            }
            if (pu.body.valid()) { pu.body_model = model; pu.details_car = {}; }
        }
        if (!pu.body.valid()) { want(id, Part::Body, model, at, h, now); continue; }
        (ent ? street : players)++;
        keep_drawn(pu, is_car, now);
        if (is_car) {
            if (!(pu.body == my_car)) apply_vehicle(pu, pu.body, r, now);
            if (parked && pu.body == my_car) continue; // we sit in it: it is not pulled back to where it stood
            if (parked) { // it stands: moved only when it is not where its owner's game has it (pushed, rolled)
                Vector3 c = native::GET_ENTITY_COORDS(pu.body);
                if ((mp::Vec3{c.x, c.y, c.z} - at).length2() > 0.25f || std::fabs(mp::wrap_angle(native::GET_ENTITY_HEADING(pu.body) - h)) > 0.1f) place_vehicle(pu.body, r, at, h, fresh);
                continue;
            }
            if (pu.body == my_car) continue; // we took its wheel: it is ours to drive, not pulled along its old road
            place_vehicle(pu.body, r, at, h, fresh, &pu);
            if (pu.driver.valid() && now >= pu.check_us) { // once a second: a driver the game took away is asked for again
                pu.check_us = now + 1'000'000;
                if (!native::DOES_ENTITY_EXIST(pu.driver)) pu.driver = Entity{};
            }
            if (r.meta.model2 && !pu.driver.valid()) want(id, Part::Driver, r.meta.model2, at, h, now);
            else if (!r.meta.model2 && pu.driver.valid()) delete_entity(pu.driver);
            continue;
        }
        // Another game's pedestrian or mission actor. Dead there: dead here. Hurt or killed
        // here (our shots, our car): its owner's game is told and does it to the real one;
        // if that game does not agree within five seconds, the ped gets a new body.
        if (ent) {
            const bool dead = (r.sample.flags & mp::kFlagDead) != 0;
            if (dead && !pu.dead) {
                pu.dead = true; pu.dead_us = now;
                native::SET_ENTITY_HEALTH(pu.body, 0);
            } else if (!pu.dead && g_cfg.npc_damage && pu.hp > 0 && now >= pu.check_us) {
                pu.check_us = now + 100'000;
                // The server hears only harm it saw us do: a shot of ours, a thing we threw going
                // off, our car, our fists. Anything else that hurt it here (this game's own
                // street, a fall) did not happen: it gets its health, or a new body, back.
                const mp::Vec3 its = vec(native::GET_ENTITY_COORDS(pu.body));
                const float d2 = (its - pos).length2();
                const mp::Cause cause = g_blast_us && now - g_blast_us < 3'000'000 && (its - g_blast_pos).length2() < 15.0f * 15.0f ? mp::Cause::Blast
                                      : g_bullet_us && now - g_bullet_us < 1'500'000 ? mp::Cause::Bullet
                                      : at_wheel && d2 < 12.0f * 12.0f ? mp::Cause::Vehicle
                                      : !my_car.valid() && d2 < 4.0f * 4.0f ? mp::Cause::Melee : mp::Cause::Unknown;
                if (native::IS_PED_DEAD_OR_DYING(pu.body)) {
                    pu.dead = true; pu.dead_us = now; // (not dead in its own game: a new body in five seconds)
                    if (cause != mp::Cause::Unknown) g_core->harm(id, 0, true, cause);
                    static int said = 0;
                    if (said < 20) { said++; log(cause != mp::Cause::Unknown ? "killed a %s of player %d's game: telling it" : "a %s of player %d's game died here by no doing of ours: it gets a new body", mission ? "mission actor" : "pedestrian", r.meta.owner); }
                } else {
                    int hp = native::GET_ENTITY_HEALTH(pu.body);
                    if (hp < pu.hp) { // what it lost here
                        if (cause != mp::Cause::Unknown) g_core->harm(id, pu.hp - hp, false, cause);
                        else { hp = pu.hp; native::SET_ENTITY_HEALTH(pu.body, hp); }
                    }
                    // Its health is the server's count: lower there (another game hurt it, or its own street did) is lower here.
                    if (r.meta.look.known == mp::kLookHealth && r.meta.look.health > 0 && r.meta.look.health < hp) {
                        hp = r.meta.look.health;
                        native::SET_ENTITY_HEALTH(pu.body, hp);
                    }
                    pu.hp = hp;
                }
            } else if (pu.dead && !dead && now - pu.dead_us > 5'000'000) {
                delete_entity(pu.body);
                pu.dead = false;
                continue;
            }
            if (pu.dead) continue;
        }
        // A player the server says is dead lies where it fell; alive again, it gets a new body.
        if (!ent) {
            const bool dead = (r.sample.flags & mp::kFlagDead) != 0;
            if (dead && !pu.dead) {
                pu.dead = true; pu.seated = false;
                native::SET_ENTITY_INVINCIBLE(pu.body, 0);
                native::SET_ENTITY_HEALTH(pu.body, 0);
                log("player %u is dead", id);
            } else if (!dead && pu.dead) {
                pu.dead = false;
                delete_entity(pu.body);
                continue;
            }
            if (pu.dead) continue;
        }
        // A ped: in a car (its own, or as the passenger of another player's) or on foot.
        // A car claim that the server has not accepted has no id here. Wait for it.
        const bool in_car = !ent && g_cfg.vehicles && r.has_meta && (r.sample.flags & mp::kFlagVehicle) && mp::is_entity(r.meta.car);
        uint64_t car_model = in_car ? r.meta.model2 : 0;
        Entity ride;
        int seat = -1;
        const uint16_t sid = car_model ? r.meta.car : mp::kNoLink;
        if (car_model && r.meta.seat != 0) { // it rides: in the car that id is, wherever this game holds it
            ride = car_by_sid(sid);
            if (ride.valid() && !native::DOES_ENTITY_EXIST(ride)) ride = Entity{};
            seat = r.meta.seat <= 15 ? r.meta.seat - 1 : 0;
            if (g_can.passengers && ride.valid()) { // a seat the car does not have: it stands beside it (put in the last one it would sit on whoever has that)
                const int most = native::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(ride);
                if (most >= 0 && most < 32 && seat >= most) {
                    if (pu.seated) { native::CLEAR_PED_TASKS(pu.body); pu.seated = false; pu.seated_car = {}; pu.seat_us = pu.enter_us = 0; }
                    native::SET_ENTITY_COORDS_NO_OFFSET(pu.body, v3(at + mp::Vec3{2.5f, 0, 0}));
                    continue;
                }
            }
            car_model = 0;
            if (!ride.valid()) { native::SET_ENTITY_COORDS_NO_OFFSET(pu.body, v3(at)); continue; }
        }
        if (car_model) pu.car_left_us = now;
        // Its car is another one now (another id, or another model), or the game removed it:
        // the old one is let go, for whoever shows that id next. On foot it keeps the car it
        // left for a while: the entry that says where it stands is a moment away.
        if (pu.car.valid() && (!native::DOES_ENTITY_EXIST(pu.car) || (pu.car == my_car && mp::is_entity(pu.car_sid) && g_core->my_car() == pu.car_sid) || (car_model && (pu.car_model != car_model || pu.car_sid != sid)) ||
                               (!car_model && now - pu.car_left_us > 6'000'000))) {
            let_go(pu.car_sid, pu.car, pu.car_model, now);
            pu.car_sid = mp::kNoLink; pu.seated = false;
        }
        if (car_model && !pu.car.valid()) {
            pu.car_sid = sid;
            pu.car = adopt_car(sid, car_model, id, !g_at_wheel); // the car it needs may be standing here already, under that id (even ours, if we only ride in it)
            if (pu.car.valid()) {
                pu.car_model = car_model; pu.seated = false; pu.details_car = {};
                native::SET_VEHICLE_ENGINE_ON(pu.car);
                static int said = 0;
                if (said < 20) { said++; log("player %u drives a car that was standing here (id %u)", id, sid); }
            } else if (auto l = g_loose.find(sid); l == g_loose.end() || !(l->second.e == g_my_car)) want(id, Part::Car, car_model, at, h, now); // (we still sit in it: see yield_wheel)
        }
        if (car_model && pu.car.valid()) {
            ride = pu.car;
            place_vehicle(pu.car, r, at, h, fresh, pu.car == my_car ? nullptr : &pu);
            if (!(pu.car == my_car)) apply_vehicle(pu, pu.car, r, now);
        }
        if (ride.valid()) {
            const bool changed = !pu.seated || pu.seat != seat || pu.seated_car != ride;
            // From its feet into a car that stands near it: it walks in, as the game animates it.
            // A car that moves, or is far, or 3.5 s without getting in: put in its seat outright.
            const float ped_car = (vec(native::GET_ENTITY_COORDS(pu.body)) - vec(native::GET_ENTITY_COORDS(ride))).length();
            const bool slow = r.sample.vel.length() < 3.0f;
            if (changed && !pu.seated && g_can.enter && slow && ped_car < 8.0f) {
                native::TASK_ENTER_VEHICLE(pu.body, ride, 3000, seat, 2.0f);
                pu.enter_us = now; pu.leave_us = 0;
                pu.seated = true; pu.seated_car = ride; pu.seat = seat; pu.pace = 0; pu.seat_us = now; pu.seat_fails = 0;
                continue;
            }
            const bool entering = pu.enter_us && now - pu.enter_us < 3'500'000 && slow && ped_car < 8.0f && !changed;
            if (!entering) pu.enter_us = 0;
            // Also checked once a second: the game moved the ped out, or never let it in (that seat is
            // taken, or there is none such). Three misses in a row: it stands by the car meanwhile and
            // is tried every five seconds.
            if (changed || now - pu.seat_us > (pu.seat_fails >= 3 ? 5'000'000u : 1'000'000u)) {
                pu.seat_us = now;
                const bool in = !changed && native::IS_PED_IN_ANY_VEHICLE(pu.body) && native::GET_VEHICLE_PED_IS_USING(pu.body) == ride;
                if (changed || in) pu.seat_fails = 0;
                else if (!entering && pu.seat_fails < 255) ++pu.seat_fails;
                if (in) { proven(mp::kAbleSeats | (pu.enter_us ? mp::kAbleEnterExit : 0u)); pu.enter_us = 0; }
                if (!in && !entering) {
                    if (pu.seat_fails >= 3) native::SET_ENTITY_COORDS_NO_OFFSET(pu.body, v3(at));
                    native::SET_PED_INTO_VEHICLE(pu.body, ride, seat);
                    pu.seated = true; pu.seated_car = ride; pu.seat = seat; pu.pace = 0;
                }
            }
            continue;
        }
        // On its way into a car over there: it walks into ours of that id, into the same seat. If
        // it gives up, or is not in after six seconds, it stands where its own game has it again.
        const uint16_t board = !ent && g_cfg.vehicles && g_can.enter && r.has_meta && !(r.sample.flags & mp::kFlagVehicle) && mp::is_entity(r.meta.car) ? r.meta.car : mp::kNoLink;
        if (board == mp::kNoLink) pu.board_sid = mp::kNoLink;
        else {
            const Entity car = car_by_sid(board);
            const int into = r.meta.seat - 1;
            const bool there = car.valid() && native::DOES_ENTITY_EXIST(car) && (vec(native::GET_ENTITY_COORDS(car)) - at).length() < 10.0f && (vec(native::GET_ENTITY_COORDS(pu.body)) - at).length() < 8.0f;
            if (there && pu.board_sid != board) {
                native::TASK_ENTER_VEHICLE(pu.body, car, 6000, into, 2.0f);
                pu.board_sid = board; pu.enter_us = now; pu.leave_us = 0;
                pu.seated = true; pu.seated_car = car; pu.seat = into; pu.pace = 0; pu.seat_us = now; pu.seat_fails = 0;
            }
            if (there && pu.seated && pu.seated_car == car && pu.enter_us && now - pu.enter_us < 6'000'000) { pu.ped2 = r.detail.ped2; continue; }
        }
        if (pu.seated) {
            // Out of a car that stands, near where its own game has it: it climbs out, as the game
            // animates it; otherwise its tasks are cleared and it is put where it is.
            const Entity was = pu.seated_car;
            const bool can_leave = g_can.leave && was.valid() && native::DOES_ENTITY_EXIST(was) && r.sample.vel.length() < 3.0f &&
                                   native::IS_PED_IN_ANY_VEHICLE(pu.body) && (vec(native::GET_ENTITY_COORDS(was)) - at).length() < 8.0f;
            pu.seated = false; pu.seated_car = {}; pu.seat_us = 0; pu.enter_us = 0;
            if (can_leave) { native::TASK_LEAVE_VEHICLE(pu.body, was); pu.leave_us = now; }
            else { native::CLEAR_PED_TASKS(pu.body); pu.leave_us = 0; }
        }
        // Climbing out takes a moment: meanwhile it is left to it, unless it is far from where it should be.
        if (pu.leave_us) {
            if (now - pu.leave_us < 2'500'000 && native::IS_PED_IN_ANY_VEHICLE(pu.body) && (vec(native::GET_ENTITY_COORDS(pu.body)) - at).length() < 8.0f) { pu.ped2 = r.detail.ped2; continue; }
            pu.leave_us = 0;
        }
        // A ragdoll task can itself cause a fall in this game. Only give it to an
        // invincible puppet; a damageable shared ped shows the state on its label.
        if (g_cfg.ped_states && (r.detail.ped & mp::kPedRagdoll) && (!ent || !g_cfg.npc_damage)) {
            if (now >= pu.ragdoll_us) {
                pu.ragdoll_us = now + 250'000;
                native::REQUEST_RAGDOLL(pu.body);
            }
            if ((vec(native::GET_ENTITY_COORDS(pu.body)) - at).length2() > 2.25f)
                native::SET_ENTITY_COORDS_NO_OFFSET(pu.body, v3(at), true);
            pu.pace = 0;
        } else {
            pu.ragdoll_us = 0;
            drive_on_foot(pu, r, at, fresh ? g_core->render_vel(r, now) : mp::Vec3{}, h, now);
            const uint8_t began = g_cfg.ped_states && g_cfg.ped_tasks && !ent ? static_cast<uint8_t>(r.detail.ped2 & ~pu.ped2) : 0;
            if ((began & mp::kPedJump) && g_can.task_jump) { native::TASK_JUMP(pu.body); pu.task_us = now; }
            else if ((began & mp::kPedClimb) && g_can.task_climb) { native::TASK_CLIMB(pu.body); pu.task_us = now; }
        }
        pu.ped2 = r.detail.ped2;
    }
    if (going_off()) return; // a native it stands on faulted just now: what it read may be zeros
    spawn_begin_wanted(now);
    release_unwanted_models(now);
    // A place a script marked "use": our key, inside it, says so to the server.
    if (g_cfg.marks) {
        const bool down = !g_typing && g_overlay.foreground() && (GetAsyncKeyState(g_cfg.use_key) & 0x8000) != 0;
        if (down && !g_use_down && !me_dead) {
            for (const auto& [n, mk] : g_core->marks()) {
                if (mk.kind != mp::MarkKind::Use || mk.world != g_core->world() || (mk.pos - pos).length2() > mk.radius * mk.radius) continue;
                if (!g_core->send_use(n)) log("use of mark %d: the press before it has no answer yet", n);
                break;
            }
        }
        g_use_down = down;
    }
    g_core->answer_looks(now, 12, [&](const mp::LookMsg& m) { return look(me, m); });
    if (now >= g_next_ready_us) report_ready(now);
    trace_puppets(pos, now);
    if (g_cfg.probe) probe_frame(me, pos, now);
    const uint64_t worked_us = mp::now_us() - now; // before the drawing: its cost is the screen's size, not the street's
    const uint64_t drawing_us = mp::now_us();
    draw_scene(me, pos, now);
    g_draw_ms += (static_cast<float>(mp::now_us() - drawing_us) * 1e-3f - g_draw_ms) * 0.05f;
    ++g_frames;
    // What all this cost the game's frame, smoothed. Over the budget: street life is shown
    // less far; well under it: further again.
    {
        const float ms = static_cast<float>(worked_us) * 1e-3f;
        g_frame_ms += (ms - g_frame_ms) * 0.05f;
        g_frame_max_ms = std::max(g_frame_max_ms, ms);
        if (now >= g_next_budget_us) {
            g_next_budget_us = now + 2'000'000;
            if (g_cfg.frame_budget_ms > 0) {
                if (g_frame_ms > g_cfg.frame_budget_ms) g_show_radius = std::max(60.0f, g_show_radius * 0.85f);
                else if (g_frame_ms < g_cfg.frame_budget_ms * 0.6f) g_show_radius = std::min(400.0f, g_show_radius * 1.1f);
            }
        }
    }
    if (now - g_last_status_us > 10'000'000) {
        const double secs = g_last_status_us ? static_cast<double>(now - g_last_status_us) * 1e-6 : 0.0;
        if (secs > 0 && secs < 30) log("status: %.1f frames a second; names over the picture %.2f ms of a frame, and %.2f ms on a thread of their own", g_frames / secs, static_cast<double>(g_draw_ms), g_overlay.show_us() * 1e-3);
        g_frames = 0;
        g_last_status_us = now;
        log("status: our part of a frame %.2f ms (worst %.1f), street life shown to %.0f m, %d spawns set aside, world %u%s", static_cast<double>(g_frame_ms), static_cast<double>(g_frame_max_ms),
            static_cast<double>(g_show_radius), spawn_stalled(), g_core->world(), away ? ", away" : "");
        g_frame_max_ms = 0;
        if (g_off.n || g_off.missing) log("status: what is shown is %.2f m from where it should be on average, %.2f m at worst (id %u); %u looks found something not made yet", g_off.n ? g_off.sum / g_off.n : 0.0, static_cast<double>(g_off.worst), g_off.worst_id, g_off.missing);
        g_off = {};
        if (g_even.n) log("status: from frame to frame who walks here moves %.2f m/s faster or slower than it should, on average (%u looks)", g_even.sum / g_even.n, g_even.n);
        g_even = {};
        if (g_trace_file) fflush(g_trace_file);
        log("status: rtt %.1f ms, %d players and %d street or mission things shown, %s (sharing %d street, %d mission), health on the server %d%s, me at %.1f %.1f %.1f heading %.2f rad%s", g_core->rtt_ms(), players, street,
            authority ? "street authority" : "street from another game", g_shared, g_shared_mission, g_core->health(), g_core->host() ? ", host" : "", pos.x, pos.y, pos.z, heading,
            my_car.valid() ? ", in a vehicle" : "");
    }
}

// Runs once per game frame, on a game script thread.
void on_frame() {
    if (!take()) return;
    __try { frame(); }
    __finally { give(); }
}

} // namespace

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_module = module;
        DisableThreadLibraryCalls(module);
        load_settings();
        load_identity();
        set_off_handler(on_switched_off, after_switched_off);
        start(module, on_frame, g_cfg.enabled, g_cfg.time_scale); // switched off: the game is not touched at all
        if (!g_cfg.enabled) log("off: set enabled=1 in vicemp.ini to connect");
    } else if (reason == DLL_PROCESS_DETACH) {
        // The module is pinned (hook.cpp start), so this is the game closing (`reserved` set);
        // a FreeLibrary that got through anyway (`reserved` null) also takes the hook out.
        // First the detour stops running frames. Then the goodbye, so the others see us leave at
        // once and not stand frozen until the server gives up on us. Only if nothing holds the
        // session (the thread that held it may be gone already). The goodbye is built on the stack
        // and sent with one sendto: nothing is allocated under the loader lock. No thread is
        // waited for here (that would deadlock on the loader lock): the keep-alive and overlay
        // threads see g_quit, or are ended with the process.
        stop(reserved == nullptr);
        g_quit = true;
        if (take()) {
            if (g_core && g_core->connected()) g_core->disconnect();
            give();
        }
    }
    return TRUE;
}
