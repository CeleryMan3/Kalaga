// The dedicated server: sessions, validation of client-owned movement, and replication
// with spatial interest management. Needs no game files and no GPU.
#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace mp {

struct ServerConfig {
    std::string bind;               // "": every address, IPv4 and IPv6. Or one address of either kind
    uint16_t port = 30120;
    int tick_rate = 60;
    int max_players = 100;
    float cell_size = 128.0f;       // metres: the spatial grid
    float interest_radius = 400.0f; // players further than this are not replicated
    float interest_lookahead_s = 1.5f; // ...unless they close in this fast: shown early by how far they close in this time (up to a quarter of the radius)
    int max_client_kbps = 800;      // outbound budget per client (at least min_client_kbps of the tick rate: 67 at 60 Hz)
    float max_speed = 120.0f;       // m/s: faster movement is refused
    int timeout_ms = 5000;
    std::string password;           // clients must know it to join (empty: open server)
    // Joins: at most join_burst at once from one address (an IPv6 /64), then one a second; at
    // most joins_per_s from everywhere; at most max_per_ip players from one address. Loopback
    // (bots and tests on this machine) is not limited unless limit_loopback.
    int join_burst = 4;
    int joins_per_s = 50;
    int max_per_ip = 8;
    bool limit_loopback = false;
    int remember_after_s = 30;      // a name played less than this is not added to the saved world (nor is its car left standing)
    int mission_quiet_s = 120;      // a player's mission it has said nothing of for this long is over
    std::string key_file;           // where the server's key pair lives (empty: a new key every start)
    bool send_on_change = true;     // skip updates the viewer can already predict
    float send_error_m = 0.03f;     // ...to within this, plus 0.5 mm per metre of distance
    float fire_range = 300.0f;      // metres: how far a shot reaches
    bool entities = true;           // clients may share street pedestrians and vehicles
    float authority_radius = 80.0f;  // metres: of players this close, the lowest slot's game populates the street
    int max_street = 40;            // street things taken from one player (0..40); fewer on big servers: each is replicated to everyone near
    bool mission_entities = true;   // what a mission of a player's game made is taken from any player (indices 40..62), not only the street's authority
    float entity_reach = 400.0f;    // metres: how far from its owner a shared entity may be (its parked car: anywhere)
    int host_grace_s = 20;          // seconds the session's host may be on a loading screen before another player's game takes over the clock and the weather
    int script_budget_ms = 4;       // what scripts and admin commands may take of a tick; the rest waits for the next one
    int script_handler_ms = 20;     // a script's handler that runs longer is stopped
    int away_hold_s = 120;          // seconds a player whose game is not running (a loading screen) keeps its mission's things and its parked car listed
    bool away_safe = true;          // ...and is not hit, unless it was being shot at when it stopped
    int autosave_s = 60;            // seconds between saves of the world while anyone is here
    int orphan_car_s = 600;         // seconds a car stays where it stands after its owner has left the server (0: it goes with its owner)
    // Health is the server's: a player starts with 100, a hit takes hit_damage (0: hits are
    // only reported), at 0 the player is dead for everyone until respawn_ms have passed and
    // its own game shows it alive again. Unhurt for regen_after_ms, it gains regen_per_s.
    int hit_damage = 20;
    // An explosion of a thrown or launched thing takes blast_damage at its middle, falling
    // to nothing at blast_radius metres (0: explosions are only shown).
    int blast_damage = 60;
    float blast_radius = 6.0f;
    // Before a shot or a blast costs health, the games of up to three others who stand within
    // witness_m of it are asked whether a wall is in the way. (The server has no map.)
    bool walls = true;
    float witness_m = 120.0f;
    int respawn_ms = 5000;
    int regen_per_s = 2;
    int regen_after_ms = 10000;
    std::string world_file;         // players' last places, world variables and scripts' data live here (empty: nothing is kept)
    std::string ban_file;           // banned addresses, one per line (empty: bans last until the server stops)
    std::vector<std::string> scripts; // Lua files (script.hpp)
    std::string script_text;        // Lua source given directly (tests)
    std::function<void(const std::string&)> log; // joins, leaves, answers to commands, scripts' lines (empty: nowhere)
};

struct ServerStats {
    std::vector<uint32_t> tick_us; // work per tick (packets in + simulation + replication)
    uint64_t ticks = 0, late_ticks = 0;
    uint64_t pkts_in = 0, pkts_out = 0, bytes_out = 0;
    uint64_t bad_packets = 0, violations = 0, rejected = 0, rate_limited = 0;
    uint64_t records = 0, suppressed = 0; // entity updates sent, and skipped as predictable
    uint64_t bad_auth = 0;                // Connects sealed with the wrong key (wrong password)
    uint64_t shots = 0, hits = 0, blasts = 0, shed_shots = 0; // shed: tracers a full line went without
    uint64_t migrations = 0;    // sessions that carried on from a new address
    uint64_t wrong_version = 0; // datagrams of another protocol version (answered with ours)
    uint64_t entity_msgs = 0, entity_records = 0;
    uint64_t deaths = 0, kicks = 0, refused_banned = 0, saves = 0, harms = 0;
    uint64_t harm_refused = 0; // reports of harm to another game's ped that the reporter was not seen to do
    uint64_t uses = 0;         // use-key presses in a mark, passed to the scripts
    uint64_t name_taken = 0; // Connects refused: the name's saved record belongs to another player's key
    uint64_t join_limited = 0, replayed = 0, shed_events = 0; // joins held back; Connects seen before; reliable events a full queue went without
    uint64_t expired_events = 0; // hit events that waited past their deadline and were never sent
    uint64_t stale_owner = 0;    // street records from a game older than that index's last hand-over (a late packet)
    uint64_t interest_early = 0; // looks at something beyond the radius because it is closing in
    uint64_t save_tick_us = 0;  // what handing the last save to the saver cost the tick
    uint64_t seats_contested = 0; // states of a passenger in a seat another one has
    uint64_t walls_asked = 0, walls_stopped = 0, walls_unseen = 0; // hits others' games were asked about; those a wall stopped; those nobody answered for in time
    uint64_t walls_moved = 0;  // hits that were forgotten because one of the two was moved to another world, left or died meanwhile
    uint64_t walls_alone = 0, walls_busy = 0, walls_full = 0, walls_near = 0; // hits nobody was asked about: no game near that can tell; those near asked too much already; too many waiting; point blank
    uint64_t looks_sent = 0, looks_held = 0, looks_unanswered = 0; // questions about walls sent (repeats too); those a client's budget had no room for yet; games that never answered one
    std::vector<uint32_t> wall_us; // how long each verdict took, microseconds (the first 100,000)
    uint64_t harm_held = 0; // harm that waited for room in its owner's queue
    uint64_t harm_merged = 0, car_handovers = 0, vars_refused = 0; // harm reports folded into one per ped per tick; street cars taken over; host variables refused
    uint64_t stale_epoch = 0;  // messages of a world their sender had been moved out of
    uint64_t chat_missed = 0;  // lines of chat a player with too many waiting was not sent
    uint64_t reached = 0;      // entries into an Area mark
    uint64_t recv_cut = 0, flood_drops = 0; // reads stopped so the tick could come round; packets over a sender's limit, not opened
    uint64_t script_us = 0, script_max_us = 0, script_behind = 0, shed_script = 0; // scripts and admin commands: time in all, the most in one tick, ticks that left some for the next, events let go
    int peak_players = 0, peak_entities = 0;
    // Where a tick's time goes, in microseconds summed over all ticks: packets in, the grid,
    // replication (interest and encoding), shots and the reliable lane, the socket flush.
    uint64_t phase_us[5] = {};
};

class Server {
public:
    explicit Server(ServerConfig cfg);
    ~Server();
    bool start();                             // binds the socket, reads the world and the scripts
    std::string error() const;                // when start() said no: why
    // An admin command, from any thread: players, kick, ban, unban, bans, say, vars, set, save, help.
    // The answer goes to the log, on the server's next tick.
    void command(const std::string& line);
    void run(const std::atomic<bool>& stop);  // blocks until `stop`
    const ServerStats& stats() const;         // read after run() returns
    uint16_t port() const;
    std::string public_key() const;           // hex, after start(): clients can pin it

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

} // namespace mp
