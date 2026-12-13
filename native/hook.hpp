// vicemp native SDK: our own hook into the game (Xbox Series build 1.0.2.1 under larp,
// VIctory or darner). It finds the game image, binds the script natives by their 64-bit
// ids, and calls one function of ours once per game frame on a game script thread.
// Natives may only be called from that function.
//
// The techniques (reading each native's id out of its handler, ticking from
// PLAYER_PED_ID, the per-program task token for async creates) were worked out by
// ViceHook (MIT, (c) 2026 Ethan Aldrich); this is an independent, smaller
// implementation with no fibers, no overlay and no plugin loader.
#pragma once
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <cstring>
#include <type_traits>

namespace vmp {

#pragma pack(push, 1)
struct Entity {
    uint64_t a = 0, b = 0;
    bool valid() const { return a != 0 || b != 0; }
    bool operator==(const Entity& o) const { return a == o.a && b == o.b; }
};
struct Vector3 {
    float x = 0, y = 0, z = 0, w = 0; // the VM's 16-byte vector; w is ignored
};
#pragma pack(pop)

void log(const char* fmt, ...);

// Starts a thread that waits for the game image, binds the natives and installs the
// per-frame tick. `on_frame` then runs once per game frame. With `hook` false it only
// opens the log: nothing in the game is touched.
// `scale`: also take a hook on SET_TIME_SCALE (below).
void start(void* module, void (*on_frame)(), bool hook = true, bool scale = false);
// The game's speed. Nothing reads it (the game has no native for that), so the plugin listens
// to SET_TIME_SCALE instead: what the game's scripts last asked for is remembered, and while it
// is held their calls set 1. Speeds the game sets without that native (its own code, not a
// script) are not seen.
void hold_time_scale(bool on);
bool time_scale_asked(float& scale); // what a script last asked for; 1 if none has. False: no hook, so not known
bool time_scale_hooked();
bool ready();
bool native_exists(uint64_t id);
uint32_t game_build();
// A native that faults three times is dropped (native_exists says false from then on): this
// counts those, so what was asked of native_exists can be asked again when it changes.
uint32_t natives_generation();
// One fault of a native everything stands on (the player, entities existing, their place,
// deleting them), or 300 faulted frames in a row, and the plugin is off until the game restarts.
// `on_off` runs once then, on the tick thread (natives may be called), to undo what it did.
// `after` runs in the frames that follow, for as long as it returns true (1200 frames at most).
void set_off_handler(void (*on_off)(), bool (*after)() = nullptr);
bool switched_off();
// True from the moment a native the plugin cannot do without faults: the rest of that frame
// does nothing more in the game (calls answer zero, no creation is begun) and sends nothing.
bool going_off();
// The clean-up (`on_off`) runs with natives answering again, all but the one the plugin went
// off for. Each step of it goes through attempt(): a step that faults does not stop the ones
// after it. Returns false when it faulted.
bool attempt(void (*step)(), const char* what);
int native_faults(uint64_t id); // how often this native has faulted
int faults_total();
uint64_t last_fault();          // the last native that faulted (0: none)
const char* off_reason();
// DllMain's detach: no frame runs again; the hook is taken out too when `unloading` (FreeLibrary).
void stop(bool unloading);

// The raw call: up to 32 argument cells in, 16 result cells out (zeroed when the
// native is missing or faulted). Only inside on_frame.
uint64_t* call(uint64_t id, const uint64_t* args, int argc);

namespace detail {
inline void push(uint64_t* cells, int& n, uint64_t v) { if (n < 32) cells[n++] = v; }
template <typename T> inline void put(uint64_t* cells, int& n, const T& v) {
    static_assert(sizeof(T) <= 16, "an argument is one or two cells");
    uint64_t c[2] = {0, 0};
    std::memcpy(c, &v, sizeof(T));
    push(cells, n, c[0]);
    if (sizeof(T) > 8) push(cells, n, c[1]);
}
} // namespace detail

template <typename R, typename... A> inline R invoke(uint64_t id, A... args) {
    uint64_t cells[32];
    int n = 0;
    (detail::put(cells, n, args), ...);
    uint64_t* ret = call(id, cells, n);
    if constexpr (!std::is_void_v<R>) {
        R out{};
        std::memcpy(&out, ret, sizeof(R));
        return out;
    }
}

// Reads game memory that may not be there: false instead of a fault.
bool read_mem(uint64_t address, void* out, size_t n);

// Creating a ped or a vehicle is asynchronous in this game: begin, then poll once a frame.
struct SpawnTask {
    uint64_t holder[4] = {};
    uint64_t since_ms = 0;
    bool active = false;
};
bool spawn_ped_begin(uint64_t model_key, Vector3 pos, float heading, SpawnTask& task);
bool spawn_vehicle_begin(uint64_t model_key, Vector3 pos, float heading, SpawnTask& task);
// 0: still running, 1: done (`out` is the ped), -1: failed.
int spawn_poll(SpawnTask& task, Entity& out);
// A creation that did not finish in ten seconds cannot be let go (releasing a running task
// corrupts the game's heap): it is set aside, at most kMaxStalled of them. While that many
// wait, nothing new is begun. Call once a frame: true when one of them has finished after
// all, with what it made in `out` (for the caller to delete; not valid: it made nothing).
constexpr int kMaxStalled = 8;
bool spawn_reap(Entity& out);
int spawn_stalled();
bool can_spawn(bool vehicle); // this build is the one creations are known for, and it has the native

// The natives the multiplayer plugin uses: ids from the public NativeDB for this build,
// argument layouts as ViceHook's natives.h and Kerosene (which measured them in game) give them.
// A BOOL comes back in the low byte of the first result cell.
namespace native {
template <typename... A> inline bool flag(uint64_t id, A... args) { return (invoke<uint64_t>(id, args...) & 0xFF) != 0; }

inline Entity PLAYER_PED_ID() { return invoke<Entity>(0x6471F11FF69D8A77ull); }
inline Vector3 GET_ENTITY_COORDS(Entity e) { return invoke<Vector3>(0x6C660BB25792A0F9ull, e, 0); }
inline float GET_ENTITY_HEADING(Entity e) { return invoke<float>(0x91D0AAF83DCF226Aull, e); } // radians, 0 = +Y, anticlockwise
inline Vector3 GET_ENTITY_FORWARD_VECTOR(Entity e) { return invoke<Vector3>(0xA44F6468DBED263Full, e); }
inline uint64_t GET_ENTITY_MODEL(Entity e) { return invoke<uint64_t>(0x6DEF2C9A2589560Cull, e); }
inline int GET_ENTITY_HEALTH(Entity e) { return invoke<int>(0x158C3F087DC97878ull, e); }
inline void SET_ENTITY_HEALTH(Entity e, int hp) { invoke<void>(0x742054EA53D89812ull, e, hp, 0, 0, 0, 0); }
constexpr uint64_t kEntityExists = 0xD1F0E9882BD42914ull, kDeleteEntity = 0x42E65B68B32C7387ull;
inline bool DOES_ENTITY_EXIST(Entity e) { return flag(kEntityExists, e); }
inline bool IS_ENTITY_A_PED(Entity e) { return flag(0xD225B15A307E896Eull, e); }
inline bool IS_ENTITY_A_VEHICLE(Entity e) { return flag(0xA03313B33C26950Bull, e); }
inline bool IS_PED_A_PLAYER(Entity e) { return flag(0x73934974EDACB3CBull, e); }
inline bool IS_PED_DEAD_OR_DYING(Entity e) { return flag(0x7736AFC7CCE82124ull, e, 0); }
// keep_tasks: a placement without it throws away the walk task the ped is on.
inline void SET_ENTITY_COORDS_NO_OFFSET(Entity e, Vector3 p, bool keep_tasks = false) {
    invoke<void>(0x53E25C7ADC65CCAEull, e, p, keep_tasks ? 1 : 0, keep_tasks ? 1 : 0, 0, -1.0f);
}
inline void SET_ENTITY_HEADING(Entity e, float h) { invoke<void>(0xBA3B9AE430D463F9ull, e, h); }
constexpr uint64_t kGetVelocity = 0x27306B56B7FA2D4Eull;
// Three cells: the entity (16 bytes), then at +0x10 an i32, the bone asked about: -1 is the root, the
// entity's own velocity. (0 is the first bone, with what its animation and the wheels add to it.)
inline Vector3 GET_ENTITY_VELOCITY(Entity e) { return invoke<Vector3>(kGetVelocity, e, -1); }
inline void SET_ENTITY_VELOCITY(Entity e, Vector3 v) { invoke<void>(0x91692E90E3664484ull, e, v); }
inline void SET_ENTITY_INVINCIBLE(Entity e, int on) { invoke<void>(0x3BD903475A3C78C9ull, e, on); }
inline void SET_ENTITY_AS_MISSION_ENTITY(Entity e) { invoke<void>(0xF7D1A79123E63D77ull, e, 1, 1); }
inline void SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(Entity e, int on) { invoke<void>(0x9268240B607556B2ull, e, on); }
// The handle goes in by reference, as every out-cell does here: 16-byte aligned, the game writes it 16 bytes at a time.
inline void DELETE_PED(Entity* e) { alignas(16) Entity c = *e; invoke<void>(0x066C9A3A33F10EBFull, reinterpret_cast<uint64_t>(&c)); *e = c; }
inline void SET_ENTITY_AS_NO_LONGER_NEEDED(Entity* e) { alignas(16) Entity c = *e; invoke<void>(0xE9D4698BB68E2D07ull, reinterpret_cast<uint64_t>(&c)); *e = c; }
inline void DELETE_ENTITY(Entity* e) { alignas(16) Entity c = *e; invoke<void>(kDeleteEntity, reinterpret_cast<uint64_t>(&c)); *e = c; }
// Models stream in: ask, then wait until loaded, before creating anything of that model.
inline void REQUEST_MODEL(uint64_t key) { invoke<void>(0x9DB903CF05D701C5ull, key, 0); }
inline bool HAS_MODEL_LOADED(uint64_t key) { return flag(0x622A2E49ED7C4747ull, key); }
// What kind of thing a model is (ViceHook's table, "corroborated"; Kerosene checks every model with them, full 64-bit key).
constexpr uint64_t kModelIsPed = 0x292E82253C0F6216ull, kModelIsVehicle = 0xD21824F5CAB09D98ull, kWeaponValid = 0xA30CCB4C6C838EE9ull,
                   kMaxPassengers = 0xEA19D1F9563AA0E3ull;
inline bool IS_MODEL_A_PED(uint64_t key) { return flag(kModelIsPed, key); }
inline bool IS_MODEL_A_VEHICLE(uint64_t key) { return flag(kModelIsVehicle, key); }
inline bool IS_WEAPON_VALID(uint32_t weapon) { return flag(kWeaponValid, weapon); } // Kerosene's weapon list, checked in game
inline int GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(Entity v) { return invoke<int>(kMaxPassengers, v); }
// A model this plugin asked for and no longer needs: the game may let it go (ViceHook's table, "corroborated").
constexpr uint64_t kModelRelease = 0xD742B065B5269106ull;
inline void SET_MODEL_AS_NO_LONGER_NEEDED(uint64_t key) { invoke<void>(kModelRelease, key); }
// Getting in and out of a car on foot, as the game animates it (table: "corroborated"; layouts
// from the table's argument kinds: enter (ped, car, timeout ms, seat, speed, flags),
// leave (ped, car, flags, then three the table does not name: passed as nothing)).
constexpr uint64_t kEnterVehicle = 0xB92F63573DF1AF55ull, kLeaveVehicle = 0x5B6F41FD2C24319Eull;
// The car a ped is on its way into, and the seat (-1: the driver's).
constexpr uint64_t kCarEntering = 0x27C85A0306D96E51ull, kSeatEntering = 0x29BE432D90B37A53ull;
inline Entity GET_VEHICLE_PED_IS_ENTERING(Entity ped) { return invoke<Entity>(kCarEntering, ped, 0); }
inline int GET_SEAT_PED_IS_TRYING_TO_ENTER(Entity ped) { return invoke<int>(kSeatEntering, ped); }
inline void TASK_ENTER_VEHICLE(Entity ped, Entity car, int timeout_ms, int seat, float speed) { invoke<void>(kEnterVehicle, ped, car, timeout_ms, seat, speed, 1); }
inline void TASK_LEAVE_VEHICLE(Entity ped, Entity car) { invoke<void>(kLeaveVehicle, ped, car, 0, 0, 0, 0); }
// When the game itself has the player's controls (no IS_PLAYER_CONTROL_ON in this build's table):
// the player is dead, being teleported, or the screen is faded out (all "corroborated").
constexpr uint64_t kPlayerDead = 0x98670C68D163C034ull, kTeleportActive = 0x787C014AF7A11514ull, kScreenFadedOut = 0x20D007B80AB8D37Full;
inline bool IS_PLAYER_TELEPORT_ACTIVE() { return flag(kTeleportActive); }
inline bool IS_SCREEN_FADED_OUT() { return flag(kScreenFadedOut); }
// Walking: the only way this build animates a ped's legs is a task that moves it, and while it is
// on its feet that animation is also what moves it (a velocity it is given is overwritten in the
// next frame). blend: 1 walks, 2 runs, 3 sprints.
// The ped is followed by ONE struct of 80 bytes passed by value, its fields packed (VISE's audit
// of 1.0.2.1), not by a cell for each argument: given so, the timeout was read as 0, and the game
// drops a task with no time without a word (seen in game 2026-12-13: nobody walked).
constexpr uint64_t kGoStraight = 0xB0E190742894A84Bull;
#pragma pack(push, 4)
struct GoStraight {
    float x, y, z, pad0;
    float blend;
    int32_t timeout_ms;     // -1 or more than 0
    uint8_t stop_at_end, pad1[3];
    float slide;            // within this of the place it slides onto it
    float heading;          // to face at the end, radians
    uint64_t look_at[2];    // an entity; none
    uint8_t pad2[12];
    float look[4];
};
#pragma pack(pop)
static_assert(sizeof(GoStraight) == 0x50);
inline void TASK_GO_STRAIGHT_TO_COORD(Entity ped, const GoStraight& to) {
    uint64_t cells[12];
    std::memcpy(cells, &ped, 16);
    std::memcpy(cells + 2, &to, sizeof to);
    call(kGoStraight, cells, 12);
}
// What this game makes is not drawn until a script shows it (Kerosene; here 2026-12-13: a test
// player walked beside ours for minutes, and nobody saw it).
constexpr uint64_t kVisible = 0x805BFB3500369134ull, kSetVisible = 0x37B27ED0E86B4B03ull;
inline bool IS_ENTITY_VISIBLE(Entity e) { return flag(kVisible, e); }
inline void SET_ENTITY_VISIBLE(Entity e, bool on) { invoke<void>(kSetVisible, e, on ? 1 : 0); }
inline void CLEAR_PED_TASKS(Entity ped) { invoke<void>(0xE9500D321E10C3EDull, ped, 0, 0); }
inline void SET_PED_KEEP_TASK(Entity ped, int on) { invoke<void>(0xF043FD1068E2C789ull, ped, on); }
// Vehicles.
inline bool IS_PED_IN_ANY_VEHICLE(Entity ped) { return flag(0xE2DA35F466854298ull, ped, 0, 0, 0); }
inline Entity GET_VEHICLE_PED_IS_USING(Entity ped) { return invoke<Entity>(0xE5D157829F6B52FEull, ped, 0); }
inline void SET_PED_INTO_VEHICLE(Entity ped, Entity vehicle, int seat) { invoke<void>(0x61E3F9C208A4F29Dull, ped, vehicle, seat); } // -1: the driver's
inline int GET_SEAT_PED_IS_USING(Entity ped) { return invoke<int>(0xDDD5FF1AB18934A8ull, ped); } // -1: the driver's
inline bool IS_ENTITY_A_MISSION_ENTITY(Entity e) { return flag(0xB24B442EEC7E6F09ull, e); }
inline Entity GET_PED_IN_VEHICLE_SEAT(Entity vehicle, int seat) { return invoke<Entity>(0x8F49AC9944BF22DDull, vehicle, seat); } // -1: the driver's
// The clock and the weather (ids and argument layouts as Kerosene's weather.cpp read them from the game).
inline int GET_CLOCK_HOURS() { return invoke<int>(0x3D4E6E6637D30DF7ull); }
inline int GET_CLOCK_MINUTES() { return invoke<int>(0x47DC2440B1E9DDCEull); }
inline int GET_CLOCK_SECONDS() { return invoke<int>(0x9D4A0F7F49EFE541ull); }
inline void SET_CLOCK_TIME(int h, int m, int s) { invoke<void>(0x04D21127C5AD3A60ull, h, m, s, 0); }
inline uint32_t GET_NEXT_WEATHER_TYPE_HASH_NAME() { return invoke<uint32_t>(0x09D5557CAEFDE2C9ull); }
// Forced now and kept (the game's own weather cycle stops) until CLEAR_WEATHER_TYPE_PERSIST; the 2: the clouds switch too.
inline void SET_WEATHER_TYPE_NOW_PERSIST(uint32_t hash) { invoke<void>(0x01F6A4A5A6E8B0E5ull, hash, 1, 1, 0, 0.0f, 2, 0); }
inline void CLEAR_WEATHER_TYPE_PERSIST() { invoke<void>(0xECE1B51627A201A3ull); }
// "A mission is running": the game's own scripts then start no other. The id is from the table, its meaning inferred, not yet seen working in this build.
inline void SET_MISSION_FLAG(int on) { invoke<void>(0xA57D0A7C46C570F5ull, on); }
inline void SET_VEHICLE_ENGINE_ON(Entity vehicle) { invoke<void>(0x3465D18749B305EBull, vehicle, 1, 1, 0); }
// Weapons.
inline bool IS_PED_SHOOTING(Entity ped) { return flag(0x32F80E5ECB9E97D7ull, ped); }
// Ped details. Measured in Kerosene: its on-foot checks, weapons panel and camera.
inline bool IS_PED_RAGDOLL(Entity ped) { return flag(0xA7E3A4AAB81B1688ull, ped); }
inline uint32_t GET_CURRENT_PED_WEAPON(Entity ped) {
    alignas(16) uint64_t out[2] = {};
    invoke<void>(0x465FE2ABC5781BB4ull, ped, reinterpret_cast<uint64_t>(out), 0, 0);
    return static_cast<uint32_t>(out[0]);
}
inline Vector3 GET_GAMEPLAY_CAM_COORD() { return invoke<Vector3>(0xF467A691A6ACDFDFull); }
inline Vector3 GET_GAMEPLAY_CAM_ROT() { return invoke<Vector3>(0xA7D6A859FDAD2D4Aull, 2); }
// Inferred from the 1.0.2.1 handler layouts (VISE's ped and weapon audits).
inline bool IS_PED_AIMING(Entity ped) { return flag(0x4A3021953243129Dull, ped); }
inline bool IS_AIM_CAM_ACTIVE() { return flag(0x46F61F889670BA90ull); }
inline bool IS_PED_PRESSING_HORN(Entity ped) { return flag(0x379EC409C764E2E7ull, ped); }
inline void REQUEST_RAGDOLL(Entity ped) {
    // Inferred: RagdollParams has the type, two durations and mode at +0..0x0C.
    alignas(16) uint32_t params[0x80 / 4] = {0x4349E22Bu, 350, 350, 0}; // relax
    flag(0x54B629567F80CD9Aull, ped, reinterpret_cast<uint64_t>(params));
}
inline bool IS_THROWABLE_WEAPON(uint32_t weapon) { return flag(0xED257DEECF183E94ull, weapon); }
inline bool IS_PROJECTILE_WEAPON(uint32_t weapon) { return flag(0x0D4F891477B49152ull, weapon); }
inline Entity GET_PROJECTILE_LAUNCHED_BY_PED(Entity ped) { return invoke<Entity>(0x45C31B9F8782A497ull, ped); }
// Measured: Kerosene's world marker. The two outputs are aligned VM cells.
inline bool WORLD_TO_SCREEN(Vector3 at, float& x, float& y) {
    alignas(16) float sx[4] = {}, sy[4] = {};
    if (!flag(0x3374F13934AF2850ull, at, reinterpret_cast<uint64_t>(sx), reinterpret_cast<uint64_t>(sy))) return false;
    x = sx[0]; y = sy[0];
    return x >= 0.0f && x <= 1.0f && y >= 0.0f && y <= 1.0f;
}
// Inferred: ViceHook's two BOOL arguments, both false (default line of sight).
constexpr uint64_t kLosEntity = 0xD2DC5E5303200848ull, kLosCoord = 0x394591B3F36240B7ull;
inline bool CLEAR_LOS(Entity from, Entity to) { return flag(kLosEntity, from, to, 0, 0); }
inline bool CLEAR_LOS(Entity from, Vector3 to) { return flag(kLosCoord, from, to, 0, 0); }
// What a straight line through the world hits first, answered at once. Checked in game by
// Kerosene (its impact effects): status 2 when there is an answer; `flags` what counts (1: the
// map), -1 everything; 7: through glass and what only blocks sight.
constexpr uint64_t kRay = 0x5CE1AA79C886F927ull, kRayResult = 0xAEF704E212175383ull;
inline bool RAY(Vector3 from, Vector3 to, int flags, Entity ignore, bool& hit, Vector3& at) {
    const int h = invoke<int>(kRay, from, to, flags, ignore, 7);
    alignas(16) uint64_t struck[2] = {}, end[2] = {}, normal[2] = {}, what[2] = {};
    const auto p = [](uint64_t* x) { return reinterpret_cast<uint64_t>(x); };
    if (invoke<uint32_t>(kRayResult, h, p(struck), p(end), p(normal), p(what), 0) != 2) return false;
    hit = (struck[0] & 0xFF) != 0;
    std::memcpy(&at, end, sizeof at);
    return true;
}
// Vehicle details. Inferred from ViceHook and the 1.0.2.1 vehicle handler audit.
// Body health is 0..1 in this game; the headlight group is the low beams.
inline bool ENGINE_RUNNING(Entity v) { return flag(0xD33613CFE552CF8Aull, v); }
inline bool HEADLIGHTS_ON(Entity v) { return flag(0x67AB7A0838693A63ull, v, 0xC6A2C4F2u); }
inline bool SIREN_ON(Entity v) { return flag(0x2BD8340A7E0612F6ull, v); }
inline float BODY_HEALTH(Entity v) { return invoke<float>(0x81CC3E91BDEEC47Aull, v); }
inline bool HAS_DOOR(Entity v, int door) { return flag(0x668E1BDBC2DA5019ull, v, door); }
inline float DOOR_OPEN_RATIO(Entity v, int door) { return invoke<float>(0x098A5D55219FEBD4ull, v, door); }
inline bool DOOR_BROKEN(Entity v, int door) { return flag(0xFD52CBFD168644A9ull, v, door); }
inline void SET_ENGINE_RUNNING(Entity v, bool on) { invoke<void>(0x3465D18749B305EBull, v, int(on), 1, int(!on)); }
inline void SET_HEADLIGHTS(Entity v, bool on) { invoke<void>(0x6AD351829D60F5F1ull, v, on ? 2 : 1); }
inline void SET_SIREN(Entity v, bool on) { invoke<void>(0xBF8DB1700AE93DC1ull, v, int(on)); }
inline void PLAY_HORN(Entity v) { invoke<void>(0x73018455AC002583ull, v, 650); }
inline void STOP_HORN(Entity v) { invoke<void>(0xF11E7CCD193A47CCull, v); }
inline void SET_BODY_HEALTH(Entity v, float hp) { invoke<void>(0x0D73985FAA33551Bull, v, hp); }
inline void BREAK_DOOR(Entity v, int door) { invoke<void>(0x5E39287F699930DFull, v, door, 1); }
inline void OPEN_DOOR(Entity v, int door) { invoke<void>(0x5B98DBEDAAF31C6Dull, v, door, 0, 0); }
inline void SHUT_DOOR(Entity v, int door) { invoke<void>(0xE02F15F695C3DB46ull, v, door, 0); }
inline void REPAIR_VEHICLE(Entity v) { invoke<void>(0x562E51A9867EED7Dull, v); }
// Protocol 11: a car wrecked or burning, and its front wheels (table: all "corroborated").
// A vehicle that IS_ENTITY_DEAD is a wreck. This build has no getter for the steering angle:
// it is worked out from how fast the car turns (see steer_of in plugin.cpp).
constexpr uint64_t kEntityDead = 0x18AFB44582A4E077ull, kOnFire = 0x31DA83C1E4283C8Eull, kSetEngineHealth = 0x74B9AB107423A466ull,
                   kUndriveable = 0x8EC5D56B9177B454ull, kSteerBias = 0x1611B03C7B2551EEull;
inline bool IS_ENTITY_DEAD(Entity e) { return flag(kEntityDead, e); }
inline bool IS_ENTITY_ON_FIRE(Entity e) { return flag(kOnFire, e); }
constexpr uint64_t kEngineHealth = 0xBC4DDF7E6F240053ull;
inline float VEHICLE_ENGINE_HEALTH(Entity v) { return invoke<float>(kEngineHealth, v); } // in what unit: EngineUnit, logic.hpp
inline void SET_VEHICLE_ENGINE_HEALTH(Entity v, float hp) { invoke<void>(kSetEngineHealth, v, hp); }
inline void SET_VEHICLE_UNDRIVEABLE(Entity v, bool on) { invoke<void>(kUndriveable, v, int(on)); }
inline void SET_VEHICLE_STEER_BIAS(Entity v, float bias) { invoke<void>(kSteerBias, v, bias); }
// Paint is a purchasable mod item. Layouts inferred from the VISE paint audit.
// The colour lookup also keeps arbitrary item hashes away from the fitting native.
inline bool IS_PAINT_ITEM(uint32_t item) {
    alignas(16) int r[4] = {}, g[4] = {}, b[4] = {};
    return item && flag(0xCC9674C536710C5Cull, item, reinterpret_cast<uint64_t>(r), reinterpret_cast<uint64_t>(g), reinterpret_cast<uint64_t>(b));
}
inline uint32_t PAINT_IN_SLOT(Entity v, uint32_t slot) { return invoke<uint32_t>(0x5F92584040AFFA8Bull, v, slot); }
inline void FIT_PAINT(Entity v, uint32_t paint) { invoke<void>(0xF8D9720AB9633C40ull, v, paint, 0); }
// Protocol 9. Ids and argument layouts are ViceHook's table for this build (and, where
// named, what another mod calls); none has been seen working from this plugin yet, so each
// is used only when the game has it (native_exists) and behind a switch in vicemp.ini.
constexpr uint64_t kCutscenePlaying = 0x5729033625EDA6F2ull, kSetPlayerControl = 0xD9EE36D7A7D55161ull, kPlayerIndex = 0x26A8372BB81C7A4Full,
                   kBoneCoords = 0xBF1794B1E83F8039ull, kModelDimensions = 0x2FAB58182347222Aull, kGetRotation = 0x3CD34B701F635079ull,
                   kSetRotation = 0x0121BBE16337CEB2ull, kShootBullet = 0x389F90D37989AB34ull, kAddExplosion = 0x6256DACF8290A709ull,
                   kExplosionInSphere = 0x27D3446F29D227B9ull, kTyreBurst = 0x0522993D57192214ull, kSetTyreBurst = 0x7EBEF0D1E7E88C8Dull,
                   kWindowIntact = 0xC1FA4ED3F186EF59ull, kRemoveWindow = 0xEA0D220E8BA0EA5Dull, kPedJumping = 0xFF5F4068312543A6ull,
                   kPedClimbing = 0xB74019DCAC1734B0ull, kPedFalling = 0x0E3B205C046D5EFDull, kPedSwimming = 0xED6A4B3D621CD89Cull,
                   kPedReloading = 0x739BA6AEDB4EFF39ull, kParachuteState = 0x833686498630267Dull, kIntoCover = 0xC81A652A609A243Aull,
                   kAimFromCover = 0x95CCFF1AC6674ED8ull, kTaskJump = 0xFB1F984EF51BF79Eull, kTaskClimb = 0xBCAEED0E7626033Dull;
inline bool IS_CUTSCENE_PLAYING() { return flag(kCutscenePlaying); } // Modmee and Kerosene Multi read it in game
// Takes the controls from the player, or gives them back (vise-menu: player index, on, flags 0).
inline void SET_PLAYER_CONTROL(bool on) { invoke<void>(kSetPlayerControl, invoke<int>(kPlayerIndex), int(on), 0); }
inline bool IS_PLAYER_DEAD() { return flag(kPlayerDead, invoke<int>(kPlayerIndex)); }
inline Vector3 GET_PED_BONE_COORDS(Entity ped, int bone) { return invoke<Vector3>(kBoneCoords, ped, bone, Vector3{}); }
constexpr int kHeadBone = 31086; // SKEL_Head (vise-menu)
// How far a model reaches above its origin. Two vectors come back, into buffers either layout fits (as Kerosene reads them).
inline bool MODEL_TOP(uint64_t model, float& top) {
    alignas(16) float lo[8] = {}, hi[8] = {};
    invoke<void>(kModelDimensions, model, reinterpret_cast<uint64_t>(lo), reinterpret_cast<uint64_t>(hi));
    top = hi[2];
    return std::isfinite(top) && top > 0.2f && top < 3.0f && lo[2] < 0.0f && lo[2] > -3.0f;
}
inline Vector3 GET_ENTITY_ROTATION(Entity e) { return invoke<Vector3>(kGetRotation, e, 2); } // x nose up, y lean, z heading
inline void SET_ENTITY_ROTATION(Entity e, Vector3 rot) { invoke<void>(kSetRotation, e, rot, 2, 1); }
// A bullet of `weapon` that does no damage, fired for `owner`: seen and heard, nothing more.
inline void SHOOT_BULLET(Vector3 from, Vector3 to, uint32_t weapon, Entity owner) { invoke<void>(kShootBullet, from, to, 0, 1, weapon, owner, 1, -1.0f, 1); }
// ViceHook's menu calls it with type 2; `damage` 0 keeps it to sight and sound.
inline void ADD_EXPLOSION(Vector3 at, int type, float damage) { invoke<void>(kAddExplosion, at, type, damage, 1, 0, 0.5f); }
inline bool IS_EXPLOSION_IN_SPHERE(int type, Vector3 at, float radius) { return flag(kExplosionInSphere, type, at, radius); }
inline bool TYRE_BURST(Entity v, int wheel) { return flag(kTyreBurst, v, wheel, 0); }
inline void BURST_TYRE(Entity v, int wheel) { invoke<void>(kSetTyreBurst, v, wheel, 1, 1000.0f); }
inline bool WINDOW_INTACT(Entity v, int window) { return flag(kWindowIntact, v, window); }
inline void REMOVE_WINDOW(Entity v, int window) { invoke<void>(kRemoveWindow, v, window); }
inline bool PED_STATE(uint64_t id, Entity ped) { return flag(id, ped); }
inline int GET_PED_PARACHUTE_STATE(Entity ped) { return invoke<int>(kParachuteState, ped); }
inline void TASK_JUMP(Entity ped) { invoke<void>(kTaskJump, ped, 0); }
inline void TASK_CLIMB(Entity ped) { invoke<void>(kTaskClimb, ped, 0); }
// The street. The density multipliers last one frame: stop calling them and the city comes back.
inline void NO_STREET_POPULATION_THIS_FRAME() {
    for (uint64_t id : {0x20E10293D13ADD21ull, 0x5E3FC76785AA9EBCull, 0x03D84ECC9F9C8B14ull, 0x6F1E15F3E06E2BBBull}) invoke<void>(id, 0.0f);
}
// Protocol 10. As above: ids from ViceHook's table for this build, none seen working from
// this plugin yet, each used only when the game has it and behind a switch.
constexpr uint64_t kLoadingScreen = 0x6F9A64F38E2B40A7ull, kPlayerSwitch = 0xAD6886E212DF34E0ull, kSetTimeScale = 0xAF7AB7A9697D509Full,
                   kModelValid = 0xF848F103C6D37271ull, kModelInImage = 0x8E930071290C4928ull, kFleeAttributes = 0x837128368F5D2EECull,
                   kParkedDensity = 0xC729E2B501205689ull, kAmbientDensity = 0x1DF591DA54F2AAC0ull, kRandomTrains = 0x817D5675EEA93911ull,
                   kRandomBoats = 0xB1C924780BB2BB92ull, kRandomCops = 0xFDB2AC92EFD1974Dull, kPedWalking = 0xD464F8E521B3E7B4ull,
                   kPedRunning = 0xE890D75D3AD79003ull, kPedSprinting = 0xD3F03E97A81BA832ull, kPedGettingIn = 0xA8DDB87144F9D4D4ull;
inline bool GET_IS_LOADING_SCREEN_ACTIVE() { return flag(kLoadingScreen); }
inline bool IS_PLAYER_SWITCH_IN_PROGRESS() { return flag(kPlayerSwitch); }
inline void SET_TIME_SCALE(float scale) { invoke<void>(kSetTimeScale, scale); }
inline bool IS_MODEL_VALID(uint64_t model) { return flag(kModelValid, model); }
inline bool IS_MODEL_IN_CDIMAGE(uint64_t model) { return flag(kModelInImage, model); }
inline void SET_PED_FLEE_ATTRIBUTES(Entity ped, int attributes, bool on) { invoke<void>(kFleeAttributes, ped, attributes, int(on)); }
inline void SET_DENSITY_THIS_FRAME(uint64_t id, float density) { invoke<void>(id, density); }
inline void SET_RANDOM(uint64_t id, bool on) { invoke<void>(id, int(on)); }
constexpr uint64_t kNearbyPeds = 0x8173B594DC070A03ull, kNearbyVehicles = 0x05DEF27D30079634ull;
} // namespace native

// The game's own list of the peds or vehicles around `ped` (kNearbyPeds, kNearbyVehicles),
// up to `cap`. The native writes a pointer to a managed array (count at +16, 16-byte entity
// references from +0x28: read in game by Kerosene, 2026-12-02). Returns how many, -1 when
// the list could not be read.
int nearby(uint64_t native_id, Entity ped, Entity* out, int cap);

} // namespace vmp
