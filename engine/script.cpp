#include "script.hpp"
#include <climits>

// Lua is built as C++ here (see CMakeLists.txt): its errors are exceptions, so they
// unwind through the functions below like any other.
#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <map>

// Counted in the vendored lstrlib.c: a pattern match cannot run on for ever inside one library call.
long mp_match_steps = 0;

namespace mp {

struct Script::Impl {
    ScriptApi& api;
    lua_State* L = nullptr;
    size_t used = 0;
    int budget = 0; // hook calls left for the call in hand
    bool guarded = false; // inside a protected call: only there is the memory limit applied (an error outside one would end the server)
    bool expired = false; // the outer call's time is up: every hook and every big allocation fails from here on
    int64_t deadline_us = 0; // steady clock, for the outermost call and all it sets off
    unsigned allocs = 0;
    static constexpr size_t kMaxMemory = 128u << 20;
    static constexpr int kHookEvery = 100'000, kBudget = 300; // 30 million instructions a call
    // Time too, for work done inside one library call (string.rep, upper, gsub on a huge string)
    // that the instruction count cannot see: a tick is 16 ms, so a handler gets 20 at most
    // (ServerConfig::script_handler_ms; a script's first run, `start` and `stop`, 500).
    int64_t handler_us = 20'000;
    static constexpr int64_t kLoadUs = 500'000;
    std::map<std::string, ScriptCost, std::less<>> costs; // by event
    std::string why; // the text a handler gave with its `false`

    static int64_t mono_us() {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    bool out_of_time() {
        if (!expired && guarded && deadline_us && mono_us() > deadline_us) expired = true;
        return expired;
    }

    explicit Impl(ScriptApi& a) : api(a) {}

    static void* alloc(void* ud, void* ptr, size_t osize, size_t nsize) {
        auto* self = static_cast<Impl*>(ud);
        if (!ptr) osize = 0;
        if (nsize == 0) { self->used -= osize; std::free(ptr); return nullptr; }
        if (self->guarded && nsize > osize && self->used + (nsize - osize) > kMaxMemory) return nullptr;
        // A big block, or every 256th, looks at the clock: a library call that builds huge strings stops here.
        if (self->guarded && nsize > osize && (nsize >= 4096 || (++self->allocs & 255) == 0) && self->out_of_time()) return nullptr;
        void* p = std::realloc(ptr, nsize);
        if (p) self->used = self->used - osize + nsize;
        return p;
    }
    static Impl* self(lua_State* L) { return *static_cast<Impl**>(lua_getextraspace(L)); }
    static void hook(lua_State* L, lua_Debug*) {
        Impl* me = self(L);
        if (--me->budget <= 0 || me->out_of_time()) {
            me->budget = 0;
            lua_sethook(L, hook, LUA_MASKCOUNT, 1); // and again at once if the script catches this
            luaL_error(L, "the script ran too long and was stopped");
        }
    }
    // A whole number from a script, as an int: one that does not fit is no id of anything (-1).
    static int num(lua_State* L, int i) {
        const lua_Integer v = luaL_checkinteger(L, i);
        return v < INT_MIN || v > INT_MAX ? -1 : static_cast<int>(v);
    }
    static std::string str(lua_State* L, int i) {
        size_t n = 0;
        const char* s = luaL_tolstring(L, i, &n);
        std::string out(s ? s : "", s ? n : 0);
        lua_pop(L, 1);
        return out;
    }

    static int l_on(lua_State* L) {
        luaL_checktype(L, 1, LUA_TSTRING);
        luaL_checktype(L, 2, LUA_TFUNCTION);
        lua_getfield(L, LUA_REGISTRYINDEX, "mp.handlers");
        lua_pushvalue(L, 1);
        if (lua_rawget(L, -2) != LUA_TTABLE) {
            lua_pop(L, 1);
            lua_newtable(L);
            lua_pushvalue(L, 1);
            lua_pushvalue(L, -2);
            lua_rawset(L, -4);
        }
        lua_pushvalue(L, 2);
        lua_rawseti(L, -2, static_cast<lua_Integer>(lua_rawlen(L, -2)) + 1);
        return 0;
    }
    static int l_log(lua_State* L) {
        std::string line;
        for (int i = 1, n = lua_gettop(L); i <= n; ++i) { if (i > 1) line += ' '; line += str(L, i); }
        self(L)->api.script_log(line);
        return 0;
    }
    static void push_player(lua_State* L, const PlayerInfo& p) {
        lua_createtable(L, 0, 15);
        lua_pushinteger(L, p.id); lua_setfield(L, -2, "id");
        lua_pushlstring(L, p.name.data(), p.name.size()); lua_setfield(L, -2, "name");
        lua_pushlstring(L, p.ip.data(), p.ip.size()); lua_setfield(L, -2, "ip");
        lua_pushnumber(L, p.pos.x); lua_setfield(L, -2, "x");
        lua_pushnumber(L, p.pos.y); lua_setfield(L, -2, "y");
        lua_pushnumber(L, p.pos.z); lua_setfield(L, -2, "z");
        lua_pushnumber(L, p.heading); lua_setfield(L, -2, "heading");
        lua_pushinteger(L, p.health); lua_setfield(L, -2, "health");
        lua_pushboolean(L, p.dead); lua_setfield(L, -2, "dead");
        lua_pushboolean(L, p.in_vehicle); lua_setfield(L, -2, "in_vehicle");
        lua_pushboolean(L, p.host); lua_setfield(L, -2, "host");
        lua_pushnumber(L, p.seconds); lua_setfield(L, -2, "seconds");
        lua_pushnumber(L, p.ping_ms); lua_setfield(L, -2, "ping");
        lua_pushinteger(L, p.world); lua_setfield(L, -2, "world");
        lua_pushboolean(L, p.away); lua_setfield(L, -2, "loading");
    }
    static int l_players(lua_State* L) {
        std::vector<PlayerInfo> all = self(L)->api.script_players();
        lua_createtable(L, static_cast<int>(all.size()), 0);
        for (size_t i = 0; i < all.size(); ++i) { push_player(L, all[i]); lua_rawseti(L, -2, static_cast<lua_Integer>(i) + 1); }
        return 1;
    }
    static int l_player(lua_State* L) {
        lua_Integer id = luaL_checkinteger(L, 1);
        for (const PlayerInfo& p : self(L)->api.script_players())
            if (p.id == id) { push_player(L, p); return 1; }
        lua_pushnil(L);
        return 1;
    }
    static int l_kick(lua_State* L) { lua_pushboolean(L, self(L)->api.script_kick(num(L, 1), false)); return 1; }
    static int l_ban(lua_State* L) { lua_pushboolean(L, self(L)->api.script_kick(num(L, 1), true)); return 1; }
    static int l_set_health(lua_State* L) {
        lua_pushboolean(L, self(L)->api.script_set_health(num(L, 1), num(L, 2)));
        return 1;
    }
    static int l_kill(lua_State* L) { lua_pushboolean(L, self(L)->api.script_set_health(num(L, 1), 0)); return 1; }
    static int l_say(lua_State* L) { lua_pushboolean(L, self(L)->api.script_say(-1, str(L, 1))); return 1; }
    static int l_tell(lua_State* L) {
        int id = num(L, 1);
        lua_pushboolean(L, id >= 0 && self(L)->api.script_say(id, str(L, 2)));
        return 1;
    }
    static int l_set_var(lua_State* L) { lua_pushboolean(L, self(L)->api.script_set_var(str(L, 1), str(L, 2))); return 1; }
    static int l_get_var(lua_State* L) {
        std::string v;
        if (self(L)->api.script_get_var(str(L, 1), v)) lua_pushlstring(L, v.data(), v.size()); else lua_pushnil(L);
        return 1;
    }
    static int l_save(lua_State* L) {
        std::string key = str(L, 1);
        if (lua_isnoneornil(L, 2)) { lua_pushboolean(L, self(L)->api.script_save(key, nullptr)); return 1; }
        std::string v = str(L, 2);
        lua_pushboolean(L, self(L)->api.script_save(key, &v));
        return 1;
    }
    static int l_saved(lua_State* L) {
        std::string v;
        if (self(L)->api.script_saved(str(L, 1), v)) lua_pushlstring(L, v.data(), v.size()); else lua_pushnil(L);
        return 1;
    }
    static int l_now(lua_State* L) { lua_pushnumber(L, self(L)->api.script_now()); return 1; }
    static int world_arg(lua_State* L, int i) { if (lua_isnoneornil(L, i)) return -1; const int w = num(L, i); return w < 0 ? 256 : w; } // (256: no world, refused)
    static int l_mission_start(lua_State* L) { lua_pushboolean(L, self(L)->api.script_mission_set("start", 0, str(L, 1), lua_isnoneornil(L, 2) ? std::string{} : str(L, 2), world_arg(L, 3))); return 1; }
    static int l_mission_stage(lua_State* L) {
        lua_pushboolean(L, self(L)->api.script_mission_set("stage", num(L, 1), {}, lua_isnoneornil(L, 2) ? std::string{} : str(L, 2), world_arg(L, 3)));
        return 1;
    }
    static int l_mission_end(lua_State* L) { lua_pushboolean(L, self(L)->api.script_mission_set(lua_toboolean(L, 1) ? "pass" : "fail", 0, {}, {}, world_arg(L, 2))); return 1; }
    static int l_mission(lua_State* L) {
        MissionInfo m;
        if (!self(L)->api.script_mission(m, world_arg(L, 1))) { lua_pushnil(L); return 1; }
        lua_createtable(L, 0, 7);
        if (m.world >= 0) { lua_pushinteger(L, m.world); lua_setfield(L, -2, "world"); }
        lua_pushlstring(L, m.state.data(), m.state.size()); lua_setfield(L, -2, "state");
        lua_pushlstring(L, m.name.data(), m.name.size()); lua_setfield(L, -2, "name");
        lua_pushlstring(L, m.goal.data(), m.goal.size()); lua_setfield(L, -2, "goal");
        lua_pushinteger(L, m.stage); lua_setfield(L, -2, "part");
        if (m.owner >= 0) { lua_pushinteger(L, m.owner); lua_setfield(L, -2, "owner"); }
        lua_pushboolean(L, m.cutscene); lua_setfield(L, -2, "cutscene");
        return 1;
    }
    static Vec3 vec(lua_State* L, int i) {
        return {static_cast<float>(luaL_checknumber(L, i)), static_cast<float>(luaL_checknumber(L, i + 1)), static_cast<float>(luaL_checknumber(L, i + 2))};
    }
    static int l_set_world(lua_State* L) {
        lua_pushboolean(L, self(L)->api.script_set_world(num(L, 1), num(L, 2)));
        return 1;
    }
    // mark_set(id, kind, x, y, z [, radius [, label [, world [, player]]]])
    static int l_mark_set(lua_State* L) {
        const int id = num(L, 1);
        const std::string kind = str(L, 2);
        const Vec3 at = vec(L, 3);
        const auto radius = static_cast<float>(luaL_optnumber(L, 6, 2.0));
        const std::string label = lua_isnoneornil(L, 7) ? std::string{} : str(L, 7);
        lua_pushboolean(L, self(L)->api.script_mark_set(id, kind, at, radius, label, lua_isnoneornil(L, 8) ? 0 : num(L, 8), lua_isnoneornil(L, 9) ? -1 : num(L, 9)));
        return 1;
    }
    static int l_world_keep(lua_State* L) { lua_pushboolean(L, self(L)->api.script_world_keep(num(L, 1), lua_isnoneornil(L, 2) || lua_toboolean(L, 2))); return 1; }
    static int l_mark_clear(lua_State* L) { lua_pushboolean(L, self(L)->api.script_mark_clear(num(L, 1))); return 1; }
    // A model is the game's own 64-bit name for it: an integer, or its hex digits as text ("0x...").
    static bool model(lua_State* L, int i, uint64_t& out) {
        if (lua_isinteger(L, i)) { out = static_cast<uint64_t>(lua_tointeger(L, i)); return out != 0; }
        if (lua_type(L, i) != LUA_TSTRING) return false;
        const char* s = lua_tostring(L, i);
        char* end = nullptr;
        out = std::strtoull(s, &end, 16);
        return end && end != s && !*end && out != 0;
    }
    // thing_create(kind, model, x, y, z [, heading [, world]]) -> id, or nil
    static int l_thing_create(lua_State* L) {
        uint64_t m = 0;
        const std::string kind = str(L, 1);
        if (!model(L, 2, m)) { lua_pushnil(L); return 1; }
        const int id = self(L)->api.script_thing_create(kind, m, vec(L, 3), static_cast<float>(luaL_optnumber(L, 6, 0.0)), lua_isnoneornil(L, 7) ? 0 : num(L, 7));
        if (id < 0) lua_pushnil(L); else lua_pushinteger(L, id);
        return 1;
    }
    static int l_thing_remove(lua_State* L) { lua_pushboolean(L, self(L)->api.script_thing_remove(num(L, 1))); return 1; }
    static int l_things(lua_State* L) {
        std::vector<ThingInfo> all = self(L)->api.script_things();
        lua_createtable(L, static_cast<int>(all.size()), 0);
        for (size_t i = 0; i < all.size(); ++i) {
            const ThingInfo& t = all[i];
            lua_createtable(L, 0, 8);
            lua_pushinteger(L, t.id); lua_setfield(L, -2, "id");
            lua_pushlstring(L, t.kind.data(), t.kind.size()); lua_setfield(L, -2, "kind");
            lua_pushinteger(L, static_cast<lua_Integer>(t.model)); lua_setfield(L, -2, "model");
            lua_pushnumber(L, t.pos.x); lua_setfield(L, -2, "x");
            lua_pushnumber(L, t.pos.y); lua_setfield(L, -2, "y");
            lua_pushnumber(L, t.pos.z); lua_setfield(L, -2, "z");
            lua_pushnumber(L, t.heading); lua_setfield(L, -2, "heading");
            lua_pushinteger(L, t.world); lua_setfield(L, -2, "world");
            lua_rawseti(L, -2, static_cast<lua_Integer>(i) + 1);
        }
        return 1;
    }
    static int l_traceback(lua_State* L) {
        const char* msg = lua_tostring(L, 1);
        luaL_traceback(L, L, msg ? msg : "(an error that is not text)", 1);
        return 1;
    }

    bool open() {
        L = lua_newstate(alloc, this);
        if (!L) return false;
        *static_cast<Impl**>(lua_getextraspace(L)) = this;
        static const luaL_Reg libs[] = {{LUA_GNAME, luaopen_base}, {LUA_TABLIBNAME, luaopen_table}, {LUA_STRLIBNAME, luaopen_string},
                                        {LUA_MATHLIBNAME, luaopen_math}, {LUA_UTF8LIBNAME, luaopen_utf8}};
        for (const luaL_Reg& l : libs) { luaL_requiref(L, l.name, l.func, 1); lua_pop(L, 1); }
        for (const char* gone : {"dofile", "loadfile", "load", "require"}) { lua_pushnil(L); lua_setglobal(L, gone); } // no way to the file system
        lua_newtable(L);
        lua_setfield(L, LUA_REGISTRYINDEX, "mp.handlers");
        static const luaL_Reg fns[] = {{"on", l_on}, {"log", l_log}, {"print", l_log}, {"players", l_players}, {"player", l_player}, {"kick", l_kick},
                                       {"ban", l_ban}, {"set_health", l_set_health}, {"kill", l_kill}, {"say", l_say}, {"tell", l_tell},
                                       {"set_var", l_set_var}, {"get_var", l_get_var}, {"save", l_save}, {"saved", l_saved}, {"now", l_now},
                                       {"mission_start", l_mission_start}, {"mission_stage", l_mission_stage}, {"mission_end", l_mission_end}, {"mission", l_mission},
                                       {"set_world", l_set_world}, {"world_keep", l_world_keep}, {"mark_set", l_mark_set}, {"mark_clear", l_mark_clear},
                                       {"thing_create", l_thing_create}, {"thing_remove", l_thing_remove}, {"things", l_things}};
        for (const luaL_Reg& f : fns) { lua_pushcfunction(L, f.func); lua_setglobal(L, f.name); }
        lua_sethook(L, hook, LUA_MASKCOUNT, kHookEvery);
        return true;
    }

    // Calls the function on the stack top with `nargs` arguments under it... (function, args) -> nresults.
    bool call(int nargs, int nresults, std::string& error, int64_t limit_us) {
        const bool outer = !guarded;
        if (outer) { // one budget for a handler and all it sets off: a nested event (a handler that
                     // starts a mission, sets a health) leaves the count and the clock as they are
            budget = kBudget; mp_match_steps = 0; expired = false; deadline_us = mono_us() + limit_us;
            lua_sethook(L, hook, LUA_MASKCOUNT, kHookEvery);
        }
        int base = lua_gettop(L) - nargs;
        lua_pushcfunction(L, l_traceback);
        lua_insert(L, base);
        guarded = true;
        int rc = lua_pcall(L, nargs, nresults, base);
        if (outer) { guarded = false; deadline_us = 0; expired = false; }
        if (rc != LUA_OK) {
            const char* m = lua_tostring(L, -1);
            error = m ? m : "error";
            lua_pop(L, 1);
        }
        lua_remove(L, base);
        return rc == LUA_OK;
    }
};

Script::Script(ScriptApi& api) : d_(std::make_unique<Impl>(api)) { d_->open(); }
Script::~Script() { if (d_->L) lua_close(d_->L); }

bool Script::load_text(const std::string& code, const std::string& name, std::string& error) {
    lua_State* L = d_->L;
    if (!L) { error = "no memory for the script"; return false; }
    if (luaL_loadbufferx(L, code.data(), code.size(), ("=" + name).c_str(), "t") != LUA_OK) { // text only: no precompiled code
        const char* m = lua_tostring(L, -1);
        error = m ? m : "error";
        lua_pop(L, 1);
        return false;
    }
    return d_->call(0, 0, error, Impl::kLoadUs);
}

bool Script::load_file(const std::string& path, std::string& error) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) { error = "cannot read " + path; return false; }
    std::string code;
    char b[4096];
    for (size_t n; (n = std::fread(b, 1, sizeof b, f)) > 0;) code.append(b, n);
    std::fclose(f);
    return load_text(code, path, error);
}

int Script::emit(const char* event, const ScriptArg* args, size_t count) {
    lua_State* L = d_->L;
    if (!L) return 0;
    int top = lua_gettop(L), result = 0;
    bool ran = false;
    const int64_t t0 = Impl::mono_us();
    const std::string_view name(event);
    const bool slow = name == "start" || name == "stop";
    if (!d_->guarded) d_->why.clear();
    lua_getfield(L, LUA_REGISTRYINDEX, "mp.handlers");
    if (lua_getfield(L, -1, event) == LUA_TTABLE) {
        int list = lua_gettop(L);
        lua_Integer n = static_cast<lua_Integer>(lua_rawlen(L, list));
        for (lua_Integer i = 1; i <= n; ++i) {
            lua_rawgeti(L, list, i);
            for (size_t k = 0; k < count; ++k) {
                const ScriptArg& a = args[k];
                if (a.t == ScriptArg::T::Int) lua_pushinteger(L, a.i);
                else if (a.t == ScriptArg::T::Str) lua_pushlstring(L, a.s.data(), a.s.size());
                else lua_pushnil(L);
            }
            std::string error;
            ran = true;
            if (!d_->call(static_cast<int>(count), 2, error, slow ? Impl::kLoadUs : d_->handler_us)) { d_->api.script_log(std::string("script error in '") + event + "': " + error); continue; }
            if (lua_isboolean(L, -2)) {
                if (lua_toboolean(L, -2)) { if (result == 0) result = 1; }
                else {
                    result = -1;
                    if (size_t len = 0; lua_type(L, -1) == LUA_TSTRING && d_->why.empty()) { const char* s = lua_tolstring(L, -1, &len); d_->why.assign(s, std::min<size_t>(len, 1024)); }
                }
            }
            lua_pop(L, 2);
        }
    }
    lua_settop(L, top);
    if (ran) {
        auto it = d_->costs.find(name);
        if (it == d_->costs.end()) it = d_->costs.emplace(std::string(name), ScriptCost{}).first;
        const auto us = static_cast<uint64_t>(std::max<int64_t>(Impl::mono_us() - t0, 0));
        it->second.calls++; it->second.total_us += us; it->second.max_us = std::max(it->second.max_us, us);
    }
    return result;
}
const std::string& Script::why() const { return d_->why; }
void Script::set_handler_limit(int ms) { d_->handler_us = static_cast<int64_t>(std::clamp(ms, 1, 1000)) * 1000; }
std::vector<std::pair<std::string, ScriptCost>> Script::costs() const { return {d_->costs.begin(), d_->costs.end()}; }

} // namespace mp
