// Server scripts in Lua 5.4: game modes, rules and admin helpers without touching the
// engine. A script registers handlers with on(event, fn) and calls the functions below.
//
//   Events                         handler arguments
//   start, stop, second            -
//   join                           player id              (return false to turn the player away, and a text to tell it why.
//                                  Nobody has been told of the player yet, and nobody will be)
//   respawn                        player id
//   leave                          player id, name
//   hit                            shooter id, victim id, the victim's health after
//   death                          victim id, killer id (nil: not shot by a player)
//   var                            player id, key, value   (return false to refuse the host's change)
//   chat                           player id, text        (return false to refuse the line)
//   harm                           attacker id, owner id, health taken (-1: killed), cause ("bullet", "blast", "vehicle", "melee")  (return false to refuse)
//   reach                          player id, mark id     (the player walked into an "area" mark)
//   use                            player id, mark id     (the player pressed the use key in a "use" mark; return false
//                                  to say no: its game is told so)
//   arrive                         player id, world       (after set_world: its game has followed, the player is there now)
//   mission                        state ("running", "passed", "failed", "over", "none"), name, part, owner id (nil: a script's), world (nil: everywhere)
//   command                        name, the rest of the line (return true when handled)
//
//   join, var, chat, harm, use and command are answered on the spot. The others are told at the end
//   of the tick, in their order, within the time a tick has for scripts (ServerConfig::
//   script_budget_ms): what does not fit waits for the next one. A handler that runs longer than
//   script_handler_ms is stopped. The server's `scripts` command says what each event costs.
//
//   Functions
//   log(...)                       a line in the server's log (print is the same)
//   players() / player(id)         tables: id name ip x y z heading health dead in_vehicle host seconds ping world loading
//   kick(id) ban(id)               at the end of the tick
//   set_health(id, n) kill(id)
//   say(text) tell(id, text)       a line of text to everyone / one player
//   set_var(key, value) get_var(key)   world variables, told to every client and saved. One whose name starts
//                                  with "ev." is a signal: told to who is here now, gone in ten seconds, never saved
//   set_world(id, n)               puts the player in world n (0..255; everyone starts in 0): it sees, and is seen
//                                  by, only what is in the same world (an interior, an instance of a mission)
//   world_keep(n [, on])           players who leave in world n come back to it and their place there (while the
//                                  script says so). In any other world they come back to their last place in world 0
//   mark_set(n, kind, x, y, z [, radius [, label [, world [, player]]]])
//                                  mark n (0..63) is a place the players are shown: kind "point" (only shown),
//                                  "area" (the `reach` event when a player walks in) or "use" (the `use` event
//                                  when one presses the use key in it); for one player alone if `player` is given
//   mark_clear(n)
//   thing_create(kind, model, x, y, z [, heading [, world]])
//                                  a "vehicle" or a "ped" that stands there for everyone; returns its id (nil:
//                                  no room, or a bad argument). A vehicle can be driven off. model: the game's
//                                  number for it, or its hex digits as text
//   thing_remove(id) things()      things(): tables id kind model x y z heading world
//   save(key, value) saved(key)    the script's own data, saved with the world (nil deletes)
//   now()                          seconds since the server started
//   mission_start(name, goal [, world])   a mission, kept by the server and shown to every player, or with `world` to
//   mission_stage(part, goal [, world])   those in that world alone: one at a time in each world, or one everywhere.
//   mission_end(passed [, world])         A script's comes before a player's game's, and is the script's alone to move
//                                  on and to end; false when there is none of its own there, or another one is running
//   mission([world])               a table: state name part goal owner cutscene world (nil: everywhere); nil when there is
//                                  none. Without `world`: the one everywhere, else the first that runs
//
// A script sees Lua's base, table, string, math and utf8 libraries: no files, no
// processes. One that runs too long or takes too much memory is stopped with an error.
#pragma once
#include "types.hpp"

#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mp {

struct PlayerInfo {
    int id = 0;
    std::string name, ip;
    Vec3 pos;
    float heading = 0, ping_ms = 0;
    int health = 0;
    bool dead = false, in_vehicle = false, host = false, away = false;
    int world = 0;
    double seconds = 0;
};
struct ThingInfo {
    int id = 0;
    std::string kind;
    uint64_t model = 0;
    Vec3 pos;
    float heading = 0;
    int world = 0;
};
struct MissionInfo {
    std::string state, name, goal;
    int stage = 0, owner = -1, world = -1; // world -1: everywhere
    bool cutscene = false;
};

// What a script may do to the server.
class ScriptApi {
public:
    virtual ~ScriptApi() = default;
    virtual void script_log(const std::string& line) = 0;
    virtual std::vector<PlayerInfo> script_players() = 0;
    virtual bool script_kick(int id, bool ban) = 0;
    virtual bool script_set_health(int id, int health) = 0;
    virtual bool script_say(int id, const std::string& text) = 0; // id < 0: everyone
    virtual bool script_set_var(const std::string& key, const std::string& value) = 0;
    virtual bool script_get_var(const std::string& key, std::string& value) = 0;
    virtual bool script_save(const std::string& key, const std::string* value) = 0; // null: delete
    virtual bool script_saved(const std::string& key, std::string& value) = 0;
    virtual double script_now() = 0;
    virtual bool script_mission_set(const std::string& state, int stage, const std::string& name, const std::string& goal, int world) = 0; // state: start, stage, pass, fail; world -1: everywhere
    virtual bool script_mission(MissionInfo& out, int world) = 0;
    virtual bool script_set_world(int id, int world) = 0;
    virtual bool script_world_keep(int world, bool on) = 0;
    virtual bool script_mark_set(int id, const std::string& kind, Vec3 pos, float radius, const std::string& label, int world, int player) = 0; // player < 0: everyone
    virtual bool script_mark_clear(int id) = 0;
    virtual int script_thing_create(const std::string& kind, uint64_t model, Vec3 pos, float heading, int world) = 0; // -1: refused
    virtual bool script_thing_remove(int id) = 0;
    virtual std::vector<ThingInfo> script_things() = 0;
};

struct ScriptArg {
    enum class T { Nil, Int, Str } t = T::Nil;
    long long i = 0;
    std::string_view s;
    ScriptArg() = default;
    ScriptArg(int v) : t(T::Int), i(v) {}
    ScriptArg(std::string_view v) : t(T::Str), s(v) {}
    ScriptArg(const std::string& v) : ScriptArg(std::string_view(v)) {}
    ScriptArg(const char* v) : ScriptArg(std::string_view(v)) {}
};

struct ScriptCost { uint64_t calls = 0, total_us = 0, max_us = 0; };

class Script {
public:
    explicit Script(ScriptApi& api);
    ~Script();
    bool load_file(const std::string& path, std::string& error);
    bool load_text(const std::string& code, const std::string& name, std::string& error);
    // Calls every handler of `event`. 0: none answered, 1: one returned true, -1: one returned false.
    int emit(const char* event, std::initializer_list<ScriptArg> args = {}) { return emit(event, args.begin(), args.size()); }
    int emit(const char* event, const ScriptArg* args, size_t n);
    const std::string& why() const;       // the text a handler returned with its `false`, in the last emit
    void set_handler_limit(int ms);
    std::vector<std::pair<std::string, ScriptCost>> costs() const; // what each event's handlers have taken so far

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

} // namespace mp
