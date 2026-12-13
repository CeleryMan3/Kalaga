-- A co-op mission kept by the server: mp-server --script scripts/mission_example.lua
-- Type "job" at the server's terminal to start it. Every player sees the mission, its part
-- and its goal on screen; it is the script's alone to move on and to end.
--   Part 1: everyone gets within 20 m of each other.
--   Part 2: everyone stays alive for 60 seconds. A death fails it.
-- (A player's own game can also run the mission of its world: then mission().owner is that
-- player's id and a script can only watch it, through the "mission" event.)

local held_at

local function together()
    local ps = players()
    for _, a in ipairs(ps) do
        for _, b in ipairs(ps) do
            local dx, dy = a.x - b.x, a.y - b.y
            if dx * dx + dy * dy > 20 * 20 then return false end
        end
    end
    return #ps > 0
end

local function ours()
    local m = mission()
    return m and m.state == "running" and not m.owner and m or nil
end

on("command", function(name)
    if name ~= "job" then return end
    if mission_start("Hold the corner", "Meet up: everyone within 20 m of each other") then
        held_at = nil
    else
        log("a mission is running already")
    end
    return true
end)

on("second", function()
    local m = ours()
    if not m then return end
    if m.part == 0 then
        if together() then
            mission_stage(1, "Stay alive for 60 seconds")
            held_at = now()
        end
    elseif held_at and now() - held_at >= 60 then
        mission_end(true)
        say("held it")
    end
end)

on("death", function(victim)
    if not ours() then return end
    local p = player(victim)
    mission_end(false)
    say((p and p.name or "someone") .. " went down")
end)

-- Whatever runs the mission, a script hears of every change.
on("mission", function(state, name, part, owner)
    log("mission " .. state .. ": " .. name .. " part " .. (part + 1) .. (owner and (" (player " .. owner .. "'s game)") or " (the server's)"))
end)
