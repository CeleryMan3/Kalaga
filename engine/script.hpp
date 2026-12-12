// Server scripts in Lua 5.4: game modes, rules and admin helpers without touching the
// engine. A script registers handlers with on(event, fn) and calls the functions below.
//
//   Events                         handler arguments
//   start, stop, second            -
//   join, respawn                  player id
//   leave                          player id, name
//   hit                            shooter id, victim id, the victim's health after
//   death                          victim id, killer id (nil: not shot by a player)
//   var                            player id, key, value   (return false to refuse the host's change)
//   chat                           player id, text        (return false to refuse the line)
//   harm                           attacker id, owner id, health taken (-1: killed)  (return false to refuse)
//   mission                        state ("running", "passed", "failed", "over", "none"), name, part, owner id (nil: a script's)
//   command                        name, the rest of the line (return true when handled)
//
//   Functions
//   log(...)                       a line in the server's log (print is the same)
//   players() / player(id)         tables: id name ip x y z heading health dead in_vehicle host seconds ping
//   kick(id) ban(id)               at the end of the tick
//   set_health(id, n) kill(id)
//   say(text) tell(id, text)       a line of text to everyone / one player
//   set_var(key, value) get_var(key)   world variables, told to every client and saved
//   save(key, value) saved(key)    the script's own data, saved with the world (nil deletes)
//   now()                          seconds since the server started
//   mission_start(name, goal)      the session's mission, kept by the server and shown to every player: one at a
//   mission_stage(part, goal)      time; false when a player's game (or nothing) is running one. A script's
//   mission_end(passed)            mission is the script's alone to move on and to end.
//   mission()                      a table: state name part goal owner cutscene; nil when there is none
//
// A script sees Lua's base, table, string, math and utf8 libraries: no files, no
// processes. One that runs too long or takes too much memory is stopped with an error.
#pragma once
#include "types.hpp"

#include <initializer_list>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace mp {

struct PlayerInfo {
    int id = 0;
    std::string name, ip;
    Vec3 pos;
    float heading = 0, ping_ms = 0;
    int health = 0;
    bool dead = false, in_vehicle = false, host = false;
    double seconds = 0;
};
struct MissionInfo {
    std::string state, name, goal;
    int stage = 0, owner = -1;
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
    virtual bool script_mission_set(const std::string& state, int stage, const std::string& name, const std::string& goal) = 0; // state: start, stage, pass, fail
    virtual bool script_mission(MissionInfo& out) = 0;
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

class Script {
public:
    explicit Script(ScriptApi& api);
    ~Script();
    bool load_file(const std::string& path, std::string& error);
    bool load_text(const std::string& code, const std::string& name, std::string& error);
    // Calls every handler of `event`. 0: none answered, 1: one returned true, -1: one returned false.
    int emit(const char* event, std::initializer_list<ScriptArg> args = {});

private:
    struct Impl;
    std::unique_ptr<Impl> d_;
};

} // namespace mp
