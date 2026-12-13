#pragma once
// What the plugin decides without asking the game: no Windows, no natives. The engine's own
// tests (tests/tests.cpp) run it on Linux.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "client_core.hpp"
#include "messages.hpp"

namespace vmp {

// What other players' games did to peds of ours, until our game runs a frame and does it to the
// real ones. One box for each index: a game that stands still for a minute (a loading screen)
// loses none of it, however many there were, and a kill stays a kill.
struct HarmIn {
    bool have = false, kill = false;
    uint8_t gen = 0;
    uint16_t attacker = mp::kNoLink;
    int amount = 0; // all that was taken since we last looked,
    int hp = -1;    // and what the server says is left (-1: it was never told its health)
};
class HarmBox {
public:
    void add(int k, uint8_t gen, uint16_t attacker, int amount, int hp) {
        if (k < 0 || k >= mp::kMaxOwned || amount < 0) return;
        HarmIn& h = at_[static_cast<size_t>(k)];
        if (!h.have || h.gen != gen) h = {true, false, gen, attacker, 0, -1}; // (the lane keeps the order: what comes later is newer)
        h.attacker = attacker;
        h.kill = h.kill || amount >= mp::kHarmKill || hp == 0;
        h.amount = std::min(h.amount + std::min(amount, 100000), 100000);
        if (hp >= 0) h.hp = hp;
        else if (h.hp >= 0) h.hp = std::max(0, h.hp - amount);
    }
    template <typename F> void take(F&& f) { // f(k, HarmIn), and it is empty again
        for (int k = 0; k < mp::kMaxOwned; ++k)
            if (HarmIn h = at_[static_cast<size_t>(k)]; h.have) { at_[static_cast<size_t>(k)] = {}; f(k, h); }
    }
    void clear() { at_ = {}; }

private:
    std::array<HarmIn, mp::kMaxOwned> at_{};
};

// Street cars of ours another player took: the latest for each index.
struct GivenIn { bool have = false; uint8_t gen = 0; uint16_t id = mp::kNoLink, holder = mp::kNoLink; };
class GivenBox {
public:
    void add(int k, uint8_t gen, uint16_t id, uint16_t holder) {
        if (k >= 0 && k < mp::kMaxOwned) at_[static_cast<size_t>(k)] = {true, gen, id, holder};
    }
    template <typename F> void take(F&& f) {
        for (int k = 0; k < mp::kMaxOwned; ++k)
            if (GivenIn g = at_[static_cast<size_t>(k)]; g.have) { at_[static_cast<size_t>(k)] = {}; f(k, g); }
    }
    void clear() { at_ = {}; }

private:
    std::array<GivenIn, mp::kMaxOwned> at_{};
};

// What has been done to a car of another player's, and what is left to do so it looks as theirs.
struct CarShown {
    uint8_t known = 0, on = 0, open = 0; // as mp::Detail's
    mp::VehicleLook look;                // only what was really done (`known`: the groups ever told)
    bool operator==(const CarShown&) const = default;
};
struct CarCan { bool wreck = false, tyres = false, windows = false, engine = false; }; // what this game has the natives for
struct CarWork {
    bool repair = false;     // first: the game's own repair, which undoes everything,
    bool revive = false;     // (it was shown wrecked: it can be driven again)
    bool wreck = false, burn = false;                             // and then all of the rest
    uint8_t switches = 0;                                         // of mp::kCarEngine ...: to be set as `on` says
    uint8_t burst = 0, smash = 0, tear = 0, open = 0, shut = 0;   // tyres, windows, doors
    bool health = false, engine = false, primary = false, secondary = false;
    bool any() const { return repair || wreck || burn || switches || burst || smash || tear || open || shut || health || engine || primary || secondary; }
    CarShown then; // what it shows once this is done
};
// A burst tyre, a window that went, a door torn off and a dent come back only by the game's
// repair. So when any of them is whole again over there (or the body's health rose, or a wreck
// is none any more), the car is repaired, and all that is still broken is broken again.
constexpr int kHealthRise = 20; // of 1000: less than that is the reading, not a repair
inline CarWork car_work(const CarShown& shown, const mp::Detail& d, const mp::VehicleLook& look, CarCan can) {
    constexpr uint8_t kSwitches = mp::kCarEngine | mp::kCarLights | mp::kCarSiren | mp::kCarHorn, kWreck = mp::kCarWrecked | mp::kCarBurning;
    CarWork w;
    const uint8_t known = static_cast<uint8_t>(d.known & (kSwitches | mp::kCarDoors | (can.wreck ? kWreck : 0)));
    const uint8_t groups = static_cast<uint8_t>(look.known & ~((can.tyres ? 0 : mp::kLookTyres) | (can.windows ? 0 : mp::kLookWindows) | (can.engine ? 0 : mp::kLookEngine)));
    CarShown was = shown;
    const auto gone = [&](uint8_t bit) { return (known & bit) && (was.on & bit) && !(d.on & bit); };
    w.revive = gone(mp::kCarWrecked);
    w.repair = w.revive || (gone(mp::kCarBurning) && !(known & d.on & mp::kCarWrecked)) ||
               ((groups & mp::kLookBroken) && (was.look.broken & ~look.broken)) ||
               ((groups & mp::kLookTyres) && (was.look.tyres & ~look.tyres)) ||
               ((groups & mp::kLookWindows) && (was.look.windows & ~look.windows)) ||
               ((groups & was.look.known & mp::kLookHealth) && look.health >= was.look.health + kHealthRise) ||
               ((groups & was.look.known & mp::kLookEngine) && look.engine >= was.look.engine + kHealthRise);
    if (w.repair) {
        // What was told before and is not now stays as it was: that is put back too.
        mp::VehicleLook keep = was.look;
        was = {};
        w.then.look = keep;
    } else w.then = was;
    CarShown& t = w.then;
    if (w.repair) { t.known = shown.known; t.on = shown.on; t.open = shown.open; }
    t.known |= known;
    t.on = static_cast<uint8_t>((t.on & ~known) | (d.on & known & ~mp::kCarDoors));
    if (known & mp::kCarDoors) t.open = d.open;
    t.look.known |= groups;
    if (groups & mp::kLookBroken) t.look.broken = look.broken;
    if (groups & mp::kLookTyres) t.look.tyres = look.tyres;
    if (groups & mp::kLookWindows) t.look.windows = look.windows;
    if (groups & mp::kLookHealth) t.look.health = look.health;
    if (groups & mp::kLookEngine) t.look.engine = look.engine;
    if (groups & mp::kLookPaint) { // (0: a paint it could not name)
        if (look.primary) t.look.primary = look.primary;
        if (look.secondary) t.look.secondary = look.secondary;
    }
    t.open &= static_cast<uint8_t>(~t.look.broken);
    // The work is the way from `was` to `then`.
    const uint8_t turned = static_cast<uint8_t>(((t.known ^ was.known) | (t.on ^ was.on)) & t.known);
    w.wreck = (turned & t.on & mp::kCarWrecked) != 0;
    w.burn = !(t.on & mp::kCarWrecked) && (turned & t.on & mp::kCarBurning);
    w.switches = static_cast<uint8_t>(turned & kSwitches);
    w.burst = static_cast<uint8_t>(t.look.tyres & ~was.look.tyres);
    w.smash = static_cast<uint8_t>(t.look.windows & ~was.look.windows);
    w.tear = static_cast<uint8_t>(t.look.broken & ~was.look.broken);
    if (t.known & mp::kCarDoors) {
        w.open = static_cast<uint8_t>(t.open & ~was.open);
        w.shut = static_cast<uint8_t>((w.repair ? 0x3F : was.open) & ~t.open & ~t.look.broken);
    }
    w.health = (t.look.known & mp::kLookHealth) && !(t.on & mp::kCarWrecked) && (!(was.look.known & mp::kLookHealth) || was.look.health != t.look.health);
    w.engine = (t.look.known & mp::kLookEngine) && !(t.on & kWreck) && (!(was.look.known & mp::kLookEngine) || was.look.engine != t.look.engine); // (a wreck's, and a burning one's, is 0 already)
    w.primary = t.look.primary && t.look.primary != was.look.primary;
    w.secondary = t.look.secondary && t.look.secondary != was.look.secondary;
    return w;
}

// In what unit the game has an engine's health. Other mods of this build disagree (they set
// 1000 for "whole"; its body health reads 0 to 1), so it is read off healthy cars: nothing is
// said or set until that is settled.
class EngineUnit {
public:
    // A car's engine as the game says it, and its body's health, 0..1.
    void look(float engine, float body) {
        if (!(body >= 0.99f && body <= 1.01f)) return;
        if (engine > 500.0f && engine <= 1100.0f) { if (votes_ < 16) ++votes_; }
        else if (engine > 0.5f && engine <= 1.01f) { if (votes_ > -16) --votes_; }
    }
    float full() const { return votes_ >= 4 ? 1000.0f : votes_ <= -4 ? 1.0f : 0.0f; } // 0: not known yet
    bool to_wire(float engine, uint16_t& out) const {
        if (!full() || !std::isfinite(engine) || engine > full() * 1.1f) return false;
        out = static_cast<uint16_t>(std::lround(std::clamp(engine / full(), 0.0f, 1.0f) * 100.0f) * 10); // (below 0 it burns: that is told by itself)
        return true;
    }
    float to_game(uint16_t wire) const { return static_cast<float>(wire) / 1000.0f * full(); }

private:
    int votes_ = 0;
};

// A thing we threw is gone from the game. An explosion seen where it was: it went off. None in
// the fifth of a second after: it did not (it sank, it was cleared away). The game cannot be
// asked, or something else was burning there already: that is not known, and is said so.
enum class Fate : uint8_t { Watch, Exploded, Ended, Lost };
constexpr uint64_t kFateWatch_us = 200'000;
inline Fate fate(bool can_see, uint64_t blast_us /* when one was first seen there, 0: none */, uint64_t gone_us, uint64_t now) {
    if (!can_see) return Fate::Lost;
    if (blast_us) return blast_us + 150'000 < gone_us ? Fate::Lost : Fate::Exploded;
    return now - gone_us < kFateWatch_us ? Fate::Watch : Fate::Ended;
}
// How far from the last place it was seen at it may have gone off: it flew on until the frame it went.
inline float blast_reach(float speed, float since_s) { return std::clamp(3.0f + speed * since_s, 4.0f, 12.0f); }

// How a ped that moves at `speed` m/s walks: 1 walks, 2 runs, 3 sprints; `was` how it does now
// (so it does not change back and forth on the line between two), `said` its own game's word (0:
// none). This game has nothing in between: told 1.5 it walks, 2.5 it sprints (measured in game
// 2026-12-13: 1.7, 5.5 and 6.4 m/s).
inline int gait(float speed, int was, int said) {
    if (!(speed >= 0.3f)) return 0;
    if (said) return said;
    if (was <= 0) return speed > 6.2f ? 3 : speed > 2.9f ? 2 : speed > 0.6f ? 1 : 0;
    if (was == 1) return speed > 2.9f ? 2 : 1;
    if (was == 2) return speed > 6.2f ? 3 : speed < 2.3f ? 1 : 2;
    return speed < 5.4f ? 2 : 3;
}

// --- vicemp.ini -------------------------------------------------------------------
// The `key=value` lines of the file, however long. What stands around a key or a value is not part
// of it (a password has no space at its ends: mp::valid_password).
inline std::vector<std::pair<std::string, std::string>> ini_pairs(std::string_view text) {
    const auto trim = [](std::string_view s) {
        const auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r'; };
        while (!s.empty() && blank(s.back())) s.remove_suffix(1);
        while (!s.empty() && blank(s.front())) s.remove_prefix(1);
        return s;
    };
    std::vector<std::pair<std::string, std::string>> out;
    if (text.substr(0, 3) == "\xEF\xBB\xBF") text.remove_prefix(3); // saved by an editor that marks UTF-8
    while (!text.empty()) {
        const size_t end = text.find('\n');
        const std::string_view line = trim(text.substr(0, end));
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        const size_t eq = line.find('=');
        if (line.empty() || line[0] == '#' || eq == std::string_view::npos) continue;
        out.emplace_back(trim(line.substr(0, eq)), trim(line.substr(eq + 1)));
    }
    return out;
}

// --- whose mission ----------------------------------------------------------------
// The mission shown is the one of the world we are in. Whoever's game runs it leads, be it the
// session's host or not; the others in that world follow.
inline bool leads_mission(const mp::MissionView& m, uint16_t me) { return m.state == mp::MissionSt::Running && m.owner == me; }
// Is a jump that player `who` said, in mission `serial`, one for us to follow?
inline bool follows_mission(const mp::MissionView& m, uint16_t me, int who, int serial) {
    return m.state == mp::MissionSt::Running && who >= 0 && m.owner == who && who != me && m.serial == serial;
}
// Is this game's own story to start nothing: a mission of another's (a player's, a script's) runs here.
inline bool holds_story(const mp::MissionView& m, uint16_t me) { return m.state == mp::MissionSt::Running && m.owner != me; }

// --- where the server is ----------------------------------------------------------
struct Address { // a socket address as the system has it
    std::array<uint8_t, 28> raw{};
    int len = 0;
    bool v6 = false;
    bool operator==(const Address&) const = default;
};
// All that the server's name stands for, and which of them is in use. One that does not answer is
// left for the next (an IPv6 address on a line without IPv6); while we are connected nothing is
// changed, unless the name stands for other addresses now and the old one has gone silent.
class Addresses {
public:
    static constexpr uint64_t kPatience = 4'000'000, kSilent = 2'000'000;
    // What the name gives now, in the system's order: IPv4 and IPv6 in turn, each once, eight at most.
    void offer(const std::vector<Address>& said) {
        std::vector<Address> fresh;
        std::vector<Address> kind[2];
        for (const Address& a : said) kind[a.v6].push_back(a);
        const size_t first = !said.empty() && said[0].v6;
        for (size_t i = 0; fresh.size() < 8 && (i < kind[0].size() || i < kind[1].size()); ++i)
            for (const auto& k : {kind[first], kind[1 - first]})
                if (i < k.size() && fresh.size() < 8 && std::find(fresh.begin(), fresh.end(), k[i]) == fresh.end()) fresh.push_back(k[i]);
        if (fresh.empty()) return; // no answer: what we have stays
        const auto same = list_.empty() ? fresh.begin() : std::find(fresh.begin(), fresh.end(), list_[at_]);
        if (same == fresh.end()) { next_ = std::move(fresh); return; }
        at_ = static_cast<size_t>(same - fresh.begin()); list_ = std::move(fresh); next_.clear();
    }
    const Address* now() const { return list_.empty() ? nullptr : &list_[at_]; }
    size_t count() const { return list_.size(); }
    void begin(uint64_t now_us) { since_us_ = now_us; } // a session starts at the address in use
    // True: from here on it is another address. Without a session, start a new one there.
    bool turn(bool connected, uint64_t heard_us, uint64_t now_us) {
        if (!next_.empty() && (!connected || now_us - std::min(now_us, heard_us) > kSilent)) {
            list_ = std::move(next_); next_.clear(); at_ = 0; since_us_ = now_us;
            return true;
        }
        if (connected || list_.size() < 2 || now_us - std::min(now_us, since_us_) < kPatience) return false;
        at_ = (at_ + 1) % list_.size(); since_us_ = now_us;
        return true;
    }

private:
    std::vector<Address> list_, next_;
    size_t at_ = 0;
    uint64_t since_us_ = 0;
};

} // namespace vmp
