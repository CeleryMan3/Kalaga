-- An example server script: mp-server --script scripts/example.lua --world world.txt
-- What a script can do is listed in engine/script.hpp.

on("start", function() log("example.lua: " .. (saved("visits") or 0) .. " visits so far") end)

-- Greet whoever joins, and count the visit (kept in the world file).
on("join", function(id)
    local p = player(id)
    save("visits", (tonumber(saved("visits")) or 0) + 1)
    say(p.name .. " joined (" .. #players() .. " here)")
    local kills = tonumber(saved("kills." .. p.name)) or 0
    if kills > 0 then tell(id, "welcome back: " .. kills .. " kills so far") end
end)

on("leave", function(id, name) say(name .. " left") end)

-- Keep score. `killer` is nil when the player was not shot by another player.
on("death", function(victim, killer)
    if not killer then return end
    local k, v = player(killer), player(victim)
    if not k or not v then return end
    local n = (tonumber(saved("kills." .. k.name)) or 0) + 1
    save("kills." .. k.name, n)
    say(k.name .. " got " .. v.name .. " (" .. n .. ")")
end)

-- Console commands of our own: "score" lists the kills of the players here,
-- "noon" sets everyone's clock (a variable the games follow).
on("command", function(name, rest)
    if name == "score" then
        for _, p in ipairs(players()) do log(p.name .. ": " .. (saved("kills." .. p.name) or 0)) end
        return true
    end
    if name == "noon" then set_var("time", "12:00:00"); return true end
end)

-- To keep the weather the server's own, refuse the host's and set yours:
-- on("var", function(id, key, value) if key == "weather" then return false end end)
