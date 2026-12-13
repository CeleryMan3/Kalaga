#include "client_core.hpp"

#include <charconv>
#include <cmath>
#include <cstring>

namespace mp {

namespace {
// Time since `t`, never negative: two threads may take turns with `now`s read a moment apart.
inline uint64_t since(uint64_t now, uint64_t t) { return now > t ? now - t : 0; }

// What the server says goes to the game's screen: printable UTF-8, no controls, no
// direction overrides (the rules chat is held to, with room for a whole line).
bool printable(std::string_view s, size_t max) {
    if (s.size() > max) return false;
    for (size_t at = 0; at < s.size();) {
        unsigned c = static_cast<unsigned char>(s[at++]);
        if (c < 0x80) { if (c < 32 || c == 127) return false; continue; }
        const unsigned n = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
        if (c < 0xC2 || c > 0xF4 || n > s.size() - at) return false;
        c &= 0x7F >> (n + 1);
        for (unsigned i = 0; i < n; ++i) {
            unsigned next = static_cast<unsigned char>(s[at++]);
            if ((next & 0xC0) != 0x80) return false;
            c = (c << 6) | (next & 63);
        }
        if (c < (n == 1 ? 0xA0u : n == 2 ? 0x800u : 0x10000u) || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF) || c == 0x2028 || c == 0x2029 ||
            (c >= 0x202A && c <= 0x202E) || (c >= 0x2066 && c <= 0x2069)) return false;
    }
    return true;
}

// A decimal number, read the same in every locale (sscanf's %f takes the game's decimal comma).
bool read_float(const char*& p, float& out) {
    while (*p == ' ') ++p;
    const char* start = p;
    double v = 0, scale = 1;
    bool neg = false, digits = false;
    if (*p == '-' || *p == '+') neg = *p++ == '-';
    for (; *p >= '0' && *p <= '9'; ++p) { v = v * 10 + (*p - '0'); digits = true; }
    if (*p == '.') for (++p; *p >= '0' && *p <= '9'; ++p) { scale /= 10; v += (*p - '0') * scale; digits = true; }
    if (!digits) { p = start; return false; }
    if (*p == 'e' || *p == 'E') {
        const char* e = p++;
        bool eneg = false; int ex = 0, ed = 0;
        if (*p == '-' || *p == '+') eneg = *p++ == '-';
        for (; *p >= '0' && *p <= '9' && ed < 4; ++p, ++ed) ex = ex * 10 + (*p - '0');
        if (!ed) p = e;
        else v *= std::pow(10.0, eneg ? -ex : ex);
    }
    out = static_cast<float>(neg ? -v : v);
    return std::isfinite(out);
}
} // namespace

ClientCore::ClientCore(ClientConfig cfg, uint64_t nonce, SendFn send) : cfg_(std::move(cfg)), nonce_(nonce), send_(std::move(send)) {
    random_bytes(secret_, sizeof secret_); // a new key pair for every connection
    x25519_public(pub_, secret_);
}

void ClientCore::send_sealed(const uint8_t* plain, size_t n, size_t prefix) {
    uint8_t out[kMaxDatagram + 64];
    size_t k = seal(sess_, false, plain, n, prefix, out, sizeof out);
    if (lose_ > 0) { --lose_; return; }
    if (k) send_(out, k);
}

bool ClientCore::send_chat(const std::string& text) {
    if (!connected() || chat_tries_ != 0 || !valid_chat(text)) return false;
    if (++chat_seq_ == 0) ++chat_seq_;
    chat_text_ = text;
    chat_tries_ = 20; // until the server's ChatResult, two seconds at most
    chat_sent_us_ = 0;
    return true;
}

bool ClientCore::DetailOut::due(uint64_t now, uint64_t body, uint64_t vehicle, uint8_t generation, const Detail& d, const VehicleLook& l) {
    if (detail != d || look != l || ((used || d != Detail{} || l.known) && (model != body || car != vehicle || gen != generation))) {
        detail = d; look = l; model = body; car = vehicle; gen = generation;
        used = true; tries = 3; sent_us = 0;
    }
    if (!used || (sent_us && since(now, sent_us) < (tries ? 100'000 : 2'000'000))) return false;
    if (tries) --tries;
    sent_us = now;
    return true;
}

void ClientCore::set_var(const std::string& key, const std::string& value) {
    if (state_ != St::Active || !valid_name(key) || !valid_value(value)) return;
    auto have = vars_.find(key);
    if (have != vars_.end() && have->second == value) { asks_.erase(key); return; }
    Ask& a = asks_[key];
    if (a.value != value) a = Ask{value, 0, 0};
}

bool ClientCore::send_use(int mark) {
    if (state_ != St::Active || using_.tries) return false;
    const auto k = marks_.find(mark);
    if (k == marks_.end() || k->second.kind != MarkKind::Use) return false;
    if (++use_seq_ == 0) ++use_seq_;
    using_ = {UseMsg{0, use_seq_, static_cast<uint16_t>(mark), k->second.gen}, kAskTries, 0};
    return true;
}

void ClientCore::on_answer(Reader& r) {
    AnswerMsg a;
    if (!decode(a, r)) return;
    if (a.what == Answered::Projectile) { std::erase_if(endings_, [&](const Ending& e) { return e.m.seq == a.seq; }); return; }
    if (!using_.tries || using_.m.seq != a.seq) return; // answered already
    const int mark = using_.m.mark;
    using_.tries = 0;
    if (on_use_) on_use_(mark, static_cast<UseEnd>(a.result));
}

void ClientCore::on_look(Reader& r, uint64_t now) {
    LookMsg m;
    if (!decode(m, r)) return;
    for (const Seen& s : seen_) if (s.id == m.id) { send_saw(s.id, s.saw); return; }
    for (const Asked& a : looks_) if (a.m.id == m.id) return;
    if (looks_.size() < 64) looks_.push_back({m, now});
}

void ClientCore::send_saw(uint32_t id, Sight saw) {
    uint8_t b[32];
    send_sealed(b, encode(SawMsg{tok(), id, saw}, id_, b, sizeof b), kClientPrefix);
}

void ClientCore::answer_looks(uint64_t now, int most, const std::function<Sight(const LookMsg&)>& look) {
    std::erase_if(looks_, [&](const Asked& a) { return since(now, a.us) > 500'000; }); // the server has decided without us
    if (state_ != St::Active) { looks_.clear(); return; }
    const size_t n = std::min(looks_.size(), static_cast<size_t>(std::max(most, 0)));
    for (size_t i = 0; i < n; ++i) {
        const Seen s{looks_[i].m.id, look(looks_[i].m)};
        seen_[seen_n_++ % std::size(seen_)] = s;
        send_saw(s.id, s.saw);
    }
    looks_.erase(looks_.begin(), looks_.begin() + static_cast<std::ptrdiff_t>(n));
}

void ClientCore::harm(uint16_t id, int amount, bool killed, Cause cause) {
    if (state_ != St::Active || !is_entity(id) || (amount <= 0 && !killed)) return;
    const Replica& r = replicas_[id];
    if (!r.valid) return;
    if (pending_harm_.size() >= 512 && !pending_harm_.count(id)) return;
    Harmed& h = harmed_[id];
    if (h.gen != r.gen) h = Harmed{r.gen, 0, 0, 0};
    if (h.total == kHarmKilled) return;
    h.total = killed ? kHarmKilled : static_cast<uint16_t>(h.total + std::min(amount, kHarmKilled - 1 - h.total));
    h.tries = 0; h.sent_us = 0; h.cause = cause;
    pending_harm_.insert(id);
}

static uint16_t age_of(uint64_t now, uint64_t us) { return static_cast<uint16_t>(std::min<uint64_t>(since(now, us) / 1000, kNoAge - 1)); }

void ClientCore::update(uint64_t now) {
    update_us_ = now;
    if (state_ == St::Active) {
        if (fire_again_us_ && now >= fire_again_us_) {
            uint8_t b[64];
            if (fire_again_.token == tok()) send_sealed(b, encode(fire_again_, id_, b, sizeof b), kClientPrefix);
            fire_again_us_ = 0;
        }
        if (using_.tries && (!using_.sent_us || since(now, using_.sent_us) >= 100'000)) {
            uint8_t b[64];
            using_.m.token = tok(); using_.sent_us = now;
            send_sealed(b, encode(using_.m, id_, b, sizeof b), kClientPrefix);
            if (--using_.tries == 0 && on_use_) on_use_(using_.m.mark, UseEnd::NoAnswer);
        }
        for (size_t i = 0; i < endings_.size();) {
            Ending& e = endings_[i];
            if (e.sent_us && since(now, e.sent_us) < 100'000) { ++i; continue; }
            if (e.tries-- <= 0) { endings_.erase(endings_.begin() + static_cast<long>(i)); continue; }
            uint8_t b[64];
            e.m.token = tok(); e.sent_us = now;
            if (e.launched_us) e.m.age_ms = age_of(now, e.launched_us);
            send_sealed(b, encode(e.m, id_, b, sizeof b), kClientPrefix);
            ++i;
        }
        // Street life can stop being heard when we walk away. Use the local clock so a
        // lost snapshot, or a run of them, cannot put off the sweep.
        if (now >= next_replica_sweep_us_) {
            next_replica_sweep_us_ = now + 4'000'000;
            for (size_t i = live_.size(); i-- > 0;) {
                const uint16_t id = live_[i];
                if (is_entity(id) && now > replicas_[id].updated_local_us + 10'000'000) clear_replica(id, true);
            }
        }
        if (chat_tries_ && (!chat_sent_us_ || since(now, chat_sent_us_) >= 100'000)) {
            uint8_t b[128];
            send_sealed(b, encode(ChatMsg{tok(), chat_seq_, chat_text_}, id_, b, sizeof b), kClientPrefix);
            chat_sent_us_ = now;
            if (--chat_tries_ == 0 && on_chat_end_) on_chat_end_(ChatEnd::NoAnswer, 0);
        }
        for (auto it = pending_harm_.begin(); it != pending_harm_.end();) {
            const uint16_t id = *it;
            Harmed& h = harmed_.at(id);
            if (h.sent_us && since(now, h.sent_us) < 100'000) { ++it; continue; }
            h.sent_us = now;
            HarmMsg m{tok(), id, h.gen, h.total, h.cause};
            uint8_t b[64];
            send_sealed(b, encode(m, id_, b, sizeof b), kClientPrefix);
            it = ++h.tries == 5 ? pending_harm_.erase(it) : std::next(it);
        }
        if (ready_.r.kind != ClientKind::Unknown && (!ready_sent_us_ || since(now, ready_sent_us_) >= (ready_tries_ > 0 ? 500'000u : 15'000'000u))) {
            if (ready_tries_ > 0) --ready_tries_;
            ready_sent_us_ = now;
            ready_.token = tok(); ++ready_.seq;
            uint8_t b[96];
            send_sealed(b, encode(ready_, id_, b, sizeof b), kClientPrefix);
        }
        const MissionSt said = static_cast<MissionSt>(mission_out_.m.state & 7);
        const uint64_t quiet = since(now, mission_out_.sent_us);
        // An end is said again each second for as long as the server still has our mission running:
        // three lost copies, or copies its rate limit dropped, must not leave it running for ever.
        const bool end_unheard = said != MissionSt::Running && mission_.owner == id_ && mission_.state == MissionSt::Running && quiet >= 1'000'000;
        if (mission_out_.used && (mission_out_.tries > 0 || (said == MissionSt::Running && quiet >= 5'000'000) || end_unheard) &&
            (!mission_out_.sent_us || quiet >= 250'000)) {
            if (mission_out_.tries > 0) --mission_out_.tries;
            mission_out_.sent_us = now;
            if (++mission_out_.m.seq == 0) ++mission_out_.m.seq; // every copy is newer: the last one said wins
            mission_out_.m.token = tok();
            uint8_t b[256];
            send_sealed(b, encode(mission_out_.m, id_, b, sizeof b), kClientPrefix);
        }
        for (auto it = asks_.begin(); it != asks_.end();) {
            Ask& a = it->second;
            if (since(now, a.sent_us) < 250'000 && a.sent_us) { ++it; continue; }
            if (a.tries >= 8) { it = asks_.erase(it); continue; } // refused, or lost eight times over
            a.tries++; a.sent_us = now;
            SetVarMsg m{tok(), it->first, a.value};
            uint8_t b[256];
            send_sealed(b, encode(m, id_, b, sizeof b), kClientPrefix);
            ++it;
        }
    }
    if (state_ != St::Hello && state_ != St::Connect) return;
    if (last_handshake_us_ && since(now, last_handshake_us_) < 250'000) return;
    last_handshake_us_ = now;
    // No Welcome for 3 s: the cookie is stale (the server restarted mid-handshake). Start over.
    // A new key pair with it: a session key is never used for two handshakes.
    if (state_ == St::Connect && since(now, connect_since_us_) > 3'000'000) {
        state_ = St::Hello; have_key_ = false;
        random_bytes(secret_, sizeof secret_);
        x25519_public(pub_, secret_);
    }
    uint8_t b[256];
    if (state_ == St::Hello) {
        send_(b, encode_hello(nonce_, b, sizeof b));
    } else {
        ConnectMsg m;
        m.nonce = nonce_; m.cookie = cookie_; m.name = cfg_.name;
        std::memcpy(m.client_pub, pub_, 32);
        uint8_t seed[32];
        if (from_hex(cfg_.identity, seed, 32)) {
            uint8_t text[kIdText];
            id_text(text, server_pub_, pub_, nonce_);
            m.has_id = true;
            id_public(m.id_pub, seed);
            id_sign(m.id_sig, seed, text, sizeof text);
        }
        send_sealed(b, encode(m, b, sizeof b), kConnectPrefix);
    }
}

void ClientCore::disconnect() {
    if (state_ == St::Active) {
        uint8_t b[16];
        send_sealed(b, encode_client_token(Msg::Disconnect, id_, token_, b, sizeof b), kClientPrefix);
    }
    state_ = St::Closed;
}

void ClientCore::send_state(uint64_t now, Vec3 pos, Vec3 vel, float heading, uint8_t flags, const Meta& meta, const Detail& detail) {
    if (state_ != St::Active) return;
    StateMsg m;
    m.token = tok(); m.seq = ++seq_; m.client_time = now; m.sample_time = server_time(now);
    for (int lane = 0; lane < kLanes; ++lane) m.rel_ack[lane] = rel_ack_[lane];
    m.pos = pos; m.vel = vel; m.heading = heading; m.flags = flags; m.meta = meta; m.detail = detail;
    m.heard = static_cast<uint8_t>((life_ & 127) | (dead() ? 128 : 0));
    // A passenger's seat is the server's to give (SnapshotHeader::seat): which one we say, and since when.
    const bool rides = (flags & kFlagVehicle) && meta.seat && is_entity(meta.car);
    if (const uint16_t car = rides ? meta.car : kNoLink; car != claim_car_ || (rides && meta.seat != claim_seat_)) {
        claim_car_ = car; claim_seat_ = rides ? meta.seat : 0; claim_seq_ = seq_; told_seat_ = 0xFF;
    }
    m.has_detail = player_detail_.due(now, meta.model, meta.model2, static_cast<uint8_t>(flags & (kFlagDead | kFlagVehicle)), detail, meta.look);
    uint8_t b[160];
    send_sealed(b, encode(m, id_, b, sizeof b), kClientPrefix);
}

void ClientCore::report_ready(const Ready& r) {
    if (ready_.r == r) return;
    ready_.r = r; ready_tries_ = 3; ready_sent_us_ = 0;
}

void ClientCore::report_mission(MissionSt state, uint8_t stage, bool cutscene, const std::string& name, const std::string& goal) {
    if (state_ != St::Active) return;
    MissionMsg want;
    want.state = static_cast<uint8_t>(static_cast<uint8_t>(state) | (cutscene && state == MissionSt::Running ? kMissionCut : 0));
    want.stage = stage; want.name = !name.empty() && name.size() <= kMaxName && valid_value(name) ? name : std::string("mission");
    want.goal = goal.substr(0, kMaxText);
    if (!valid_value(want.goal)) want.goal.clear();
    MissionMsg& have = mission_out_.m;
    if (mission_out_.used && have.state == want.state && have.stage == want.stage && have.name == want.name && have.goal == want.goal) return;
    if (!mission_out_.used && state != MissionSt::Running) return; // nothing of ours to end
    want.seq = have.seq;
    have = want;
    mission_out_.used = true; mission_out_.tries = 3; mission_out_.sent_us = 0;
}

void ClientCore::send_entities(uint64_t now, const OwnedEntity* list, int count) {
    if (state_ != St::Active) return;
    count = std::clamp(count, 0, kMaxOwned);
    int at = 0;
    OwnedEntity entry;
    bool pending = false;
    do { // an empty list is still said once
        EntitiesMsg m;
        m.token = tok(); m.sample_time = server_time(now);
        size_t used = kClientPrefix + 13 + kSealOverhead;
        while (at < count && m.count < kMaxEntitiesPerMsg) {
            if (!pending) {
                entry = list[at];
                if (entry.k >= kMaxOwned) { ++at; continue; }
                entry.has_detail = owned_detail_[entry.k].due(now, entry.model, entry.model2, entry.gen, entry.detail, entry.look);
                pending = true;
            }
            size_t bytes = kOwnedSize + (entry.has_detail ? detail_size(entry.detail) + look_size(entry.look) : 0);
            if (used + bytes > kMaxDatagram) break;
            m.e[m.count++] = entry;
            used += bytes;
            pending = false;
            ++at;
        }
        uint8_t b[kMaxDatagram];
        send_sealed(b, encode(m, id_, b, sizeof b), kClientPrefix);
    } while (at < count);
}

void ClientCore::send_fire(uint64_t now, Vec3 origin, Vec3 dir, float reach_m, uint32_t weapon, bool wall) {
    if (state_ != St::Active) return;
    FireMsg m;
    m.token = tok(); m.view_time = server_time(now);
    // Someone on foot is drawn where it was a moment ago (walk_late), someone who drives where it
    // is now. Who of them is hit is the server's to say: it is told how late each one near the line
    // of fire was drawn, the nearest to the muzzle first.
    if (const float len = dir.length(); cfg_.walk_late && len >= 1e-3f) {
        const Vec3 d = dir * (1.0f / len);
        float at[4] = {};
        for (uint16_t id : live_) {
            const Replica& r = replicas_[id];
            if (is_entity(id)) continue;
            const auto by = static_cast<uint8_t>(std::clamp(std::lround(late_by(r, now) * 500.0f), 0l, 255l));
            if (!by) continue;
            const Vec3 to = render_pos(r, now) - origin;
            const float along = to.x * d.x + to.y * d.y + to.z * d.z;
            if (along < -1.0f || (to - d * along).length2() > 2.5f * 2.5f) continue;
            int k = m.late_n;
            for (; k > 0 && at[k - 1] > along; --k) if (k < 4) { at[k] = at[k - 1]; m.late[k] = m.late[k - 1]; }
            if (k >= 4) continue;
            at[k] = along; m.late[k] = {id, by};
            if (m.late_n < 4) ++m.late_n;
        }
    }
    m.origin = origin; m.dir = dir; m.weapon = weapon;
    if (reach_m > 0 && std::isfinite(reach_m)) { m.reach_cm = static_cast<uint16_t>(std::clamp(std::lround(reach_m * 100.0f), 1l, 40000l)); m.wall = wall; }
    uint8_t b[96];
    if (fire_again_us_ && fire_again_.token == tok()) send_sealed(b, encode(fire_again_, id_, b, sizeof b), kClientPrefix); // the shot before this one, its second time
    send_sealed(b, encode(m, id_, b, sizeof b), kClientPrefix);
    fire_again_ = m; fire_again_us_ = now + 20'000;
}

void ClientCore::launch_projectile(uint8_t pid, Vec3 pos) {
    if (!world_pos(pos)) return;
    Launch* at = &launches_[0];
    for (Launch& l : launches_) {
        if (l.us && l.pid == pid) { at = &l; break; }
        if (l.us < at->us) at = &l; // a free one, or the oldest
    }
    *at = {pid, pos, std::max<uint64_t>(update_us_, 1)};
}

void ClientCore::send_projectile(uint8_t pid, ShotKind kind, uint8_t aux, uint32_t weapon, Vec3 pos, Vec3 vel) {
    if (!connected() || !world_pos(pos)) return;
    if (++projectile_seq_ == 0) ++projectile_seq_;
    ProjectileMsg m{tok(), projectile_seq_, pid, kind, static_cast<uint8_t>(kind == ShotKind::Exploded ? aux : 0), weapon, pos, kind == ShotKind::Flying ? vel : Vec3{}};
    if (m.vel.length2() > 290.0f * 290.0f || !m.vel.finite()) m.vel = {};
    if (!valid_projectile(m)) return;
    auto launch = [&] { return std::find_if(std::begin(launches_), std::end(launches_), [&](const Launch& l) { return l.us && l.pid == pid; }); };
    auto l = launch();
    if (l == std::end(launches_) && !is_end(kind)) { launch_projectile(pid, pos); l = launch(); }
    uint64_t launched = 0;
    if (l != std::end(launches_)) { m.from = l->from; launched = l->us; }
    if (is_end(kind) && l != std::end(launches_)) *l = Launch{};
    m.age_ms = launched ? age_of(update_us_, launched) : kNoAge;
    if (is_end(kind)) { // goes out with the next update, and again until it is answered
        if (endings_.size() >= 32) endings_.erase(endings_.begin());
        endings_.push_back({m, kAskTries, 0, launched});
        return;
    }
    uint8_t b[64];
    send_sealed(b, encode(m, id_, b, sizeof b), kClientPrefix);
}

// Samples come at uneven moments and their times are a frame's, not the movement's own:
// the place drawn is the mean of five along this much of the path, which evens that out.
constexpr float kWalkSpread = 0.04f;

// Where it was at `t_us`. Past its newest sample: carried forward from that, which is what the
// server takes us to do when it sends nothing.
WalkPath::Step ClientCore::walked(const Replica& r, uint64_t t_us) const {
    const WalkPath& w = r.path;
    if (t_us >= w.back(0).t_us) return {t_us, predict(r.sample, t_us, Model::Velocity, horizon_of(r)), r.sample.heading};
    for (int i = 1; i < w.n; ++i) {
        const WalkPath::Step &a = w.back(i), &b = w.back(i - 1);
        if (a.t_us > t_us) continue;
        const float u = static_cast<float>(t_us - a.t_us) / static_cast<float>(b.t_us - a.t_us);
        return {t_us, a.pos + (b.pos - a.pos) * u, wrap_angle(a.heading + wrap_angle(b.heading - a.heading) * u)};
    }
    return w.back(w.n - 1);
}

float ClientCore::late_by(const Replica& r, uint64_t now) const {
    if (!walks_late(r)) return 0;
    const WalkPath& w = r.path;
    const float step = static_cast<float>(since(now, w.late_us)) * 1e-6f * 0.1f; // a tenth faster or slower than it walked: not seen
    return w.late_was_s + std::clamp(w.want_s - w.late_was_s, -step, step) + kWalkSpread;
}

Vec3 ClientCore::plain_pos(const Replica& r, uint64_t now) const {
    const uint64_t t = server_time(now);
    if (!walks_late(r)) return predict(r.sample, t, cfg_.model, horizon_of(r));
    const uint64_t mid = t - static_cast<uint64_t>(late_by(r, now) * 1e6f), half = static_cast<uint64_t>(kWalkSpread * 0.5e6f);
    // (Around the first of them: positions are in the thousands, a sum of five would lose millimetres.)
    const Vec3 at = walked(r, mid).pos;
    Vec3 sum;
    for (uint64_t k : {mid - 2 * half, mid - half, mid + half, mid + 2 * half}) sum = sum + (walked(r, k).pos - at);
    return at + sum * 0.2f;
}

float ClientCore::plain_heading(const Replica& r, uint64_t now) const {
    const uint64_t t = server_time(now);
    if (!walks_late(r)) return predict_heading(r.sample, t, cfg_.model, horizon_of(r));
    return walked(r, t - static_cast<uint64_t>(late_by(r, now) * 1e6f)).heading;
}

Vec3 ClientCore::render_vel(const Replica& r, uint64_t now) const {
    if (!walks_late(r)) return r.sample.vel;
    const uint64_t mid = server_time(now) - static_cast<uint64_t>(late_by(r, now) * 1e6f);
    constexpr uint64_t half = 100'000;
    return (walked(r, mid + half).pos - walked(r, mid - half).pos) * (1.0f / (2 * half * 1e-6f));
}

Vec3 ClientCore::render_pos(const Replica& r, uint64_t now) const {
    Vec3 p = plain_pos(r, now);
    float age = static_cast<float>(since(now, r.offset_local_us)) * 1e-6f;
    return p + r.offset * std::exp(-cfg_.smoothing_rate * age);
}

float ClientCore::render_heading(const Replica& r, uint64_t now) const {
    float h = plain_heading(r, now);
    float age = static_cast<float>(since(now, r.offset_local_us)) * 1e-6f;
    return wrap_angle(h + r.heading_offset * std::exp(-cfg_.smoothing_rate * age));
}

void ClientCore::on_packet(const uint8_t* data, size_t len, uint64_t now) {
    if (len > kMaxDatagram) return;
    // The server speaks another version of the protocol and says so. Nothing proves who
    // sent this, so it only ever becomes a line in a log: the client keeps trying.
    if (uint8_t v = other_version(data, len)) {
        if (len == 4 && data[3] == kVersionReply && state_ != St::Active) server_protocol_ = v;
        return;
    }
    Reader clear(data, len);
    Msg type;
    if (!parse_header(clear, type)) return;
    if (type == Msg::Challenge) {
        ChallengeMsg m;
        if (state_ != St::Hello || !decode(m, clear) || m.nonce != nonce_) return;
        if (!cfg_.server_key.empty()) {
            uint8_t want[32];
            Session a, b;
            if (!from_hex(cfg_.server_key, want, 32)) { pin_failed_ = true; return; }
            std::memcpy(a.key, want, 32); std::memcpy(b.key, m.server_pub, 32);
            if (!same_key(a, b)) { pin_failed_ = true; return; } // not the server we were told to trust
        }
        std::memcpy(server_pub_, m.server_pub, 32);
        sess_ = Session{};
        if (!derive_key(sess_.key, secret_, server_pub_, pub_, server_pub_, cfg_.password)) return;
        have_key_ = true;
        cookie_ = m.cookie;
        state_ = St::Connect;
        connect_since_us_ = now;
        last_handshake_us_ = 0;
        update(now);
        return;
    }
    if (!have_key_) return;
    uint8_t plain[kMaxDatagram + 64];
    size_t n = open(sess_, true, data, len, kPrefix, plain, sizeof plain);
    if (!n) return; // not from our server, damaged, or a replay
    last_recv_us_ = now;
    Reader r(plain, n);
    if (!parse_header(r, type)) return;
    Reader sealed(data + kPrefix, len - kPrefix);
    const uint64_t ctr = sealed.u64(); // authenticated by open above
    switch (type) {
    case Msg::Welcome: {
        WelcomeMsg m;
        if (state_ != St::Connect || !decode(m, r)) return;
        id_ = m.id; token_ = m.token;
        offset_us_ = static_cast<int64_t>(m.server_time) - static_cast<int64_t>(now); // rough until the first echo
        has_spawn_ = m.has_spawn && world_pos(m.spawn) && std::isfinite(m.spawn_heading); spawn_ = has_spawn_ ? m.spawn : Vec3{};
        spawn_heading_ = has_spawn_ ? m.spawn_heading : 0.0f;
        max_street_ = std::min<int>(m.max_street, kMissionK0);
        state_ = St::Active;
        break;
    }
    case Msg::Reject: {
        if (state_ != St::Connect) break;
        const uint8_t why = r.u8();
        const std::string words = r.str(kMaxText);
        if (r.ok() && why <= static_cast<uint8_t>(Refusal::Script)) { refusal_ = static_cast<Refusal>(why); if (printable(words, kMaxText)) refusal_words_ = words; }
        state_ = St::Rejected;
        break;
    }
    case Msg::Answer: if (state_ == St::Active) on_answer(r); break;
    case Msg::Look: if (state_ == St::Active) on_look(r, now); break;
    case Msg::Snapshot: if (state_ == St::Active) on_snapshot(r, now, ctr); break;
    case Msg::Shots: {
        ShotsMsg m;
        std::vector<uint16_t> flew;
        if (state_ != St::Active || !on_shot_ || ctr < epoch_ctr_ || !decode(m, r)) break; // (from before our last move between worlds: of the one we left)
        for (int i = 0; i < m.count; ++i) {
            const Shot& s = m.shots[i];
            const Replica& who = replicas_[s.shooter];
            if (s.shooter == id_ || !who.joined || who.intro_ctr >= ctr || who.gen != s.gen) continue;
            if (is_end(s.kind)) continue; // (those come as reliable events)
            if (s.kind == ShotKind::Flying) { // a projectile's steps in order: nothing older than what was shown, nothing from before an end
                if (who.projectile_ctr >= ctr) continue;
                flew.push_back(s.shooter);
            }
            on_shot_(s, now);
        }
        for (uint16_t who : flew) replicas_.make(who).projectile_ctr = ctr; // (after the packet: it may carry several of one player's)
        break;
    }
    case Msg::Reliable: if (state_ == St::Active) on_reliable(r, ctr); break;
    case Msg::Disconnect: {
        uint32_t token = r.u32(); uint8_t why = r.u8();
        if (state_ != St::Active || token != token_ || !r.ok()) break;
        bye_ = why <= static_cast<uint8_t>(Bye::Closing) ? static_cast<Bye>(why) : Bye::Gone;
        state_ = St::Closed;
        break;
    }
    case Msg::PathCheck: { // the server saw us at a new address: the answer, from here, proves it is ours
        uint32_t token = r.u32(); uint64_t check = r.u64();
        if (state_ != St::Active || token != token_ || !r.ok()) break;
        uint8_t b[32];
        send_sealed(b, encode_path_reply(id_, token_, check, b, sizeof b), kClientPrefix);
        break;
    }
    default: break;
    }
}

void ClientCore::forget_key(uint16_t id, const Meta& m) {
    if (m.kind == Kind::Player || m.owner == kNoLink) return;
    auto it = owned_key_.find(static_cast<uint32_t>(m.owner) * kMaxOwned + m.k);
    if (it != owned_key_.end() && it->second == id) owned_key_.erase(it);
}

// Empties a replica. `forget` also frees an owned entity's entry: only where the caller
// holds no reference to it any more.
void ClientCore::clear_replica(uint16_t id, bool forget) {
    const Replica& old = replicas_[id];
    if (old.valid) {
        auto it = std::find(live_.begin(), live_.end(), id);
        if (it != live_.end()) { *it = live_.back(); live_.pop_back(); }
    }
    if (is_entity(id) && old.has_meta) forget_key(id, old.meta);
    if (forget && is_entity(id)) replicas_.owned_.erase(id);
    else replicas_.make(id) = Replica{};
}

// A player that is not shown any more and is still in the session: its name and its introduction stay.
void ClientCore::hide_replica(uint16_t id) {
    if (is_entity(id) || !replicas_[id].valid) return;
    auto it = std::find(live_.begin(), live_.end(), id);
    if (it != live_.end()) { *it = live_.back(); live_.pop_back(); }
    Replica& r = replicas_.make(id);
    Replica kept;
    kept.joined = r.joined; kept.gen = r.gen; kept.intro_ctr = r.intro_ctr; kept.name = r.name;
    r = kept;
}

void ClientCore::on_reliable(Reader& r, uint64_t ctr) {
    ReliableMsg m;
    while (r.left() && state_ == St::Active && decode_next(m, r)) take_reliable(m, ctr);
}

void ClientCore::take_reliable(ReliableMsg& m, uint64_t ctr) {
    // Applied in order within its lane. One that comes early (the server sends several at
    // once, and a network may shuffle them) is kept until the ones before it are here.
    const int lane = lane_of(m.kind);
    const int ahead = static_cast<int16_t>(m.id - static_cast<uint16_t>(rel_ack_[lane] + 1));
    if (ahead < 0 || ahead >= static_cast<int>(kRelHeld)) return;
    if (ahead > 0) {
        Held& h = held_[lane][m.id % kRelHeld];
        if (!h.used || h.m.id != m.id) { h.used = true; h.ctr = ctr; h.m = std::move(m); }
        return;
    }
    apply_reliable(m, ctr);
    for (;;) {
        Held& h = held_[lane][static_cast<uint16_t>(rel_ack_[lane] + 1) % kRelHeld];
        if (!h.used || h.m.id != static_cast<uint16_t>(rel_ack_[lane] + 1)) break;
        h.used = false;
        const ReliableMsg next = std::move(h.m);
        apply_reliable(next, h.ctr);
    }
}

void ClientCore::drop_signals(uint16_t from) { // kNoLink: every player's
    std::erase_if(signal_from_, [&](const auto& s) {
        if (from != kNoLink && s.second != from) return false;
        vars_.erase(s.first);
        return true;
    });
}

bool ClientCore::over_a_second_old(const std::string& stamp) const {
    uint32_t when = 0;
    const auto [end, err] = std::from_chars(stamp.data(), stamp.data() + stamp.size(), when, 16);
    return clock_ready_ && stamp.size() == 8 && err == std::errc{} && end == stamp.data() + 8 &&
           static_cast<int32_t>(static_cast<uint32_t>(server_time(last_recv_us_) / 1000) - when) > 1000;
}

void ClientCore::take_mission(const ReliableMsg& m) {
    mission_epoch_ = m.life;
    mission_.state = static_cast<MissionSt>(m.value & 7);
    mission_.cutscene = (m.value & kMissionCut) != 0;
    mission_.stage = m.damage; mission_.serial = m.other; mission_.owner = m.player;
    mission_.name = printable(m.name, kMaxName) ? m.name : std::string("mission");
    mission_.goal = printable(m.text, kMaxText) ? m.text : std::string{};
    // The server has another's mission, or ended ours: what we were saying is over.
    if (mission_.owner != id_ || mission_.state != MissionSt::Running) { if (mission_out_.used && mission_out_.tries == 0) mission_out_.used = false; }
    if (on_mission_) on_mission_(mission_);
}

void ClientCore::apply_reliable(const ReliableMsg& m, uint64_t ctr) {
    rel_ack_[lane_of(m.kind)] = m.id;
    if (m.kind == RelKind::Hit) {
        // Only a marker: what we lost is in the snapshots (SnapshotHeader::hurt). It is of a
        // moment (`name`: when, server ms in hex): more than a second late it says nothing.
        if (over_a_second_old(m.name)) late_hits_++;
        else if (on_hit_) on_hit_(m.other, m.player);
        return;
    }
    if (m.kind == RelKind::ShotEnd) {
        Shot s;
        const Replica& who = replicas_[m.player];
        if (m.player == id_ || m.value != epoch_ || !who.joined || who.gen != m.other || !get_shot_end(m, s)) return; // (value: our epoch when it was said: one of a world we have left is nothing to us)
        if (ctr > who.projectile_ctr) replicas_.make(m.player).projectile_ctr = ctr; // no step sent before this is drawn any more
        if (over_a_second_old(m.name) && s.kind == ShotKind::Exploded) { s.kind = ShotKind::Lost; s.aux = 0; } // too late to show: its marker only goes
        if (on_shot_) on_shot_(s, last_recv_us_);
        return;
    }
    if (m.kind == RelKind::Text) { if (on_text_ && !m.text.empty() && printable(m.text, kMaxText)) on_text_(m.text); return; }
    if (m.kind == RelKind::ChatResult) {
        if (chat_tries_ && m.other == static_cast<uint16_t>(chat_seq_) && m.value <= static_cast<uint8_t>(ChatEnd::Refused)) {
            chat_tries_ = 0;
            if (on_chat_end_) on_chat_end_(static_cast<ChatEnd>(m.value), m.player);
        }
        return;
    }
    if (m.kind == RelKind::Harm) {
        if (on_harm_ && m.player < kParkedK && m.value) on_harm_(m.player, static_cast<uint8_t>(m.other >> 12), m.other & 0x0FFF, m.value, m.life ? m.hp : -1);
        return;
    }
    if (m.kind == RelKind::Mission) { // of the world we are in, of one we have left, or of one we are about to hear we are in
        const auto ahead = static_cast<int8_t>(m.life - epoch_);
        if (ahead == 0) take_mission(m);
        else if (ahead > 0) mission_next_ = m;
        return;
    }
    if (m.kind == RelKind::Given) { if (on_given_) on_given_(m.player, static_cast<uint8_t>(m.value), m.other, m.hp); return; }
    if (m.kind == RelKind::Mark) {
        MarkView k;
        float x = 0, y = 0, z = 0, radius = 0;
        k.kind = static_cast<MarkKind>(m.value); k.gen = m.hp; k.world = static_cast<uint8_t>(m.other); k.label = printable(m.name, kMaxText) ? m.name : std::string{};
        const char* p = m.text.c_str();
        const bool parsed = read_float(p, x) && read_float(p, y) && read_float(p, z) && read_float(p, radius);
        if (k.kind == MarkKind::None || !parsed || !world_pos({x, y, z}) || !std::isfinite(radius) || radius < 0) marks_.erase(m.player);
        else { k.pos = {x, y, z}; k.radius = radius; marks_[m.player] = k; }
        if (on_mark_) on_mark_(m.player);
        return;
    }
    if (m.kind == RelKind::Var) {
        if (!valid_name(m.name) || !valid_value(m.text)) return;
        if (signal_key(m.name) && m.other) { // a player's game said it: good in the world it was said in, while that player is here
            const auto from = static_cast<uint16_t>(m.other - 1);
            if (m.value != epoch_ || (from != id_ && (from >= kEntityBase || !replicas_[from].joined || replicas_[from].gen != m.player))) return;
            signal_from_[m.name] = from;
        } else signal_from_.erase(m.name);
        if (signal_key(m.name)) { // a signal is heard, not kept: only the last few stay to be read
            if (!vars_.count(m.name)) {
                size_t n = 0;
                for (const auto& [k, v] : vars_) n += signal_key(k);
                if (n >= 32) { std::erase_if(vars_, [](const auto& kv) { return signal_key(kv.first); }); signal_from_.clear(); if (m.other) signal_from_[m.name] = static_cast<uint16_t>(m.other - 1); }
            }
        } else if (vars_.size() >= 256 + 32 && !vars_.count(m.name)) return;
        vars_[m.name] = m.text;
        auto a = asks_.find(m.name);
        if (a != asks_.end() && a->second.value == m.text) asks_.erase(a);
        if (on_var_) on_var_(m.name, m.text);
        return;
    }
    if (m.player >= kEntityBase) return;
    // A leave also ends what that player's game showed us (its street, its mission's actors),
    // even if the snapshot with their tombstones was lost or we are out of range by now. The
    // car it left stays: the server keeps it, and says so in its next description.
    if (m.kind == RelKind::PlayerLeft || replicas_[m.player].joined) {
        drop_signals(m.player); // what it signalled goes with it
        std::vector<uint16_t> theirs;
        for (auto& [id, rep] : replicas_.owned_) {
            if (!rep.has_meta || rep.meta.owner != m.player) continue;
            if (is_parked(rep.meta) && m.kind == RelKind::PlayerLeft) { forget_key(id, rep.meta); rep.meta.owner = kNoLink; }
            else theirs.push_back(id);
        }
        for (uint16_t id : theirs) {
            clear_replica(id, true);
            harmed_.erase(id);
            pending_harm_.erase(id);
        }
    }
    clear_replica(m.player); // whoever had this slot before is not this player
    Replica& rep = replicas_.make(m.player);
    if (m.kind == RelKind::PlayerJoined) { rep.name = valid_name(m.name) ? m.name : std::string("player"); rep.joined = true; rep.gen = m.other & 7; rep.intro_ctr = ctr; }
}

// The newest sample joins the path of someone on foot, and says how late samples come.
void ClientCore::walk_on(Replica& r, bool jump, uint64_t now) {
    if (!cfg_.walk_late) return;
    WalkPath& w = r.path;
    if (jump || (r.sample.flags & kFlagVehicle)) w.clear();
    if (r.sample.flags & kFlagVehicle) return;
    if (w.n && r.sample.t_us > w.back(0).t_us && r.sample.t_us - w.back(0).t_us < 300'000) { // (it stood still before: no word on how often samples come)
        const float is = late_by(r, now) - kWalkSpread;
        const uint64_t t = server_time(now);
        const float need = std::clamp(static_cast<float>(t - std::min(t, w.back(0).t_us)) * 1e-6f + 0.01f, 0.03f, 0.25f); // how old the one before was by now
        w.late_was_s = is; w.late_us = now;
        w.want_s += (need - w.want_s) * (need > w.want_s ? 0.3f : 0.02f); // up soon, down slowly
    }
    w.push({r.sample.t_us, r.sample.pos, r.sample.heading});
}

void ClientCore::on_snapshot(Reader& r, uint64_t now, uint64_t ctr) {
    SnapshotHeader h;
    if (!decode(h, r)) return;
    if (have_health_ && static_cast<int32_t>(h.seq - last_snap_seq_) <= 0) return; // old or duplicated, even after a wrap
    // Check the whole packet before its sequence, health or replicas take effect.
    EntityRecord records[kMaxRecords];
    if (h.count > kMaxRecords) return;
    for (int i = 0; i < h.count; ++i)
        if (!decode(records[i], r) || static_cast<uint64_t>(records[i].age_ms) * 1000 > h.server_time) return;
    if (r.left()) return;
    last_snap_seq_ = h.seq;
    if ((h.you & kYouAuthority) && !authority_) say_owned_again();
    authority_ = (h.you & kYouAuthority) != 0;
    covered_ = (h.you & kYouCovered) != 0;
    host_ = (h.you & kYouHost) != 0;
    if (have_health_ && life_ != h.life) player_detail_ = {};
    if (!have_health_ || life_ != h.life) hurt_seen_ = 0;
    health_ = std::min<int>(h.health, 100); have_health_ = true; life_ = h.life;
    const uint16_t mine = is_entity(h.car) ? h.car : kNoLink;
    if (mine != my_car_) { my_car_ = mine; if (on_car_) on_car_(mine); }
    if (h.epoch != epoch_ || h.world != world_) { // another world: nothing that was shown is there
        world_ = h.world; epoch_ = h.epoch; epoch_ctr_ = ctr;
        endings_.clear(); for (Launch& l : launches_) l = Launch{}; // what we threw is of the world we left
        fire_again_us_ = 0;
        looks_.clear(); for (Seen& x : seen_) x = Seen{}; // what we were asked about was there, and what we answered
        claim_car_ = kNoLink;
        if (using_.tries) { const int mark = using_.m.mark; using_.tries = 0; if (on_use_) on_use_(mark, UseEnd::NotNow); }
        const std::vector<uint16_t> shown = live_;
        for (uint16_t id : shown) { if (is_entity(id)) clear_replica(id, true); else hide_replica(id); }
        pending_harm_.clear(); // (harmed_ stays: ids are the whole session's, and the server goes on counting from our last sum)
        say_owned_again();
        drop_signals(kNoLink);
        std::erase_if(asks_, [](const auto& a) { return signal_key(a.first); }); // what we signalled and nobody took was of there too
        // The mission is the new world's: the one shown was the old one's, and what runs here may
        // have been told already, or is still on its way.
        if (mission_next_ && mission_next_->life == epoch_) take_mission(*std::exchange(mission_next_, std::nullopt));
        else if (mission_epoch_ != epoch_ && mission_.state != MissionSt::None) { mission_ = {}; if (on_mission_) on_mission_(mission_); }
        if (mission_next_ && static_cast<int8_t>(mission_next_->life - epoch_) <= 0) mission_next_.reset();
        if (on_world_) on_world_(world_);
    }
    ride_ = is_entity(h.ride) ? h.ride : kNoLink; seat_ = ride_ == kNoLink ? 0 : h.seat;
    // Only the answer to the seat we say now: the states in flight said another.
    if (claim_car_ != kNoLink && ride_ == claim_car_ && static_cast<int32_t>(h.ack_seq - claim_seq_) >= 0 && seat_ != claim_seat_ && seat_ != told_seat_) {
        told_seat_ = seat_;
        if (on_seat_) on_seat_(ride_, seat_);
    }
    // A car that stood and is now driven goes on under its id as its driver's car: nobody
    // is told it has gone, so what stood here under that id is dropped.
    auto driven = [this](uint16_t car) { if (is_entity(car) && replicas_[car].valid) clear_replica(car, true); };
    driven(my_car_);
    // What we lost since the last snapshot we saw: the server says the sum, so nothing lost on
    // the way, late or twice changes what is taken, and it is of this life alone.
    if (const auto lost = static_cast<uint16_t>(h.hurt - hurt_seen_); lost) {
        hurt_seen_ = h.hurt;
        if (on_damage_) on_damage_(life_, std::min<int>(lost, 100));
    }
    if (h.echo_client_time && h.echo_client_time <= now) {
        int64_t rtt = static_cast<int64_t>(now - h.echo_client_time) - static_cast<int64_t>(h.hold_us);
        if (rtt >= 0) {
            int64_t off = static_cast<int64_t>(h.server_time) + rtt / 2 - static_cast<int64_t>(now);
            const bool again = clock_n_ && now == clock_at_;
            if (again) --clock_n_;
            clock_at_ = now;
            clock_[clock_n_++ % 16] = {rtt, off};
            int n = std::min(clock_n_, 16);
            ClockSample best = clock_[0];
            for (int i = 1; i < n; ++i) if (clock_[i].rtt < best.rtt) best = clock_[i];
            if (!clock_ready_) { offset_us_ = best.offset; clock_ready_ = true; }
            else if (!again) offset_us_ += (best.offset - offset_us_) / 8; // slew: time never jumps
            rtt_ms_ = rtt_ms_ == 0 ? static_cast<float>(rtt) / 1000.0f : rtt_ms_ * 0.9f + static_cast<float>(rtt) / 10000.0f;
        }
    }

    for (int i = 0; i < h.count; ++i) {
        const EntityRecord& e = records[i];
        if (e.id == id_ || e.id == kNoLink) continue;
        const bool ent = is_entity(e.id);
        if (!ent && (e.flags & kFlagGone)) { // a player who is not here any more (it went to another world): still in the session
            const Replica& old = replicas_[e.id];
            if (old.valid && old.gen == e.gen) hide_replica(e.id);
            continue;
        }
        if (ent && (e.flags & kFlagGone)) {
            const Replica& old = replicas_[e.id];
            if (old.valid && old.gen == e.gen) clear_replica(e.id, true);
            auto harmed = harmed_.find(e.id);
            if (harmed != harmed_.end() && harmed->second.gen == e.gen) {
                harmed_.erase(harmed);
                pending_harm_.erase(e.id);
            }
            continue;
        }
        if (ent) {
            // An id says nothing of what it is: that comes with its description. Until one has
            // arrived (the server says it twice, then every 2 s) the record waits.
            const Replica& had = replicas_[e.id];
            const bool same = had.gen == e.gen && (had.valid || had.joined);
            if (e.has_meta ? e.meta.kind == Kind::Player : !(same && had.has_meta)) continue;
            const uint16_t whose = e.has_meta ? e.meta.owner : had.meta.owner;
            if (whose == id_) continue;
            if (whose != kNoLink) {
                const Replica& owner = replicas_[whose];
                if (!owner.joined || owner.intro_ctr >= ctr) continue; // its owner is not introduced yet, or this is from before the introduction
            }
        } else {
            const Replica& who = replicas_[e.id];
            if (!who.joined || who.intro_ctr >= ctr || who.gen != e.gen) continue; // not introduced yet, or a late record of whoever had the slot before
            if (e.has_meta && e.meta.kind != Kind::Player) continue;
        }
        Replica& rep = replicas_.make(e.id);
        if (ent && (rep.gen != e.gen || (!rep.valid && !rep.joined))) { // the id holds something new
            auto harmed = harmed_.find(e.id);
            if (harmed != harmed_.end() && harmed->second.gen != e.gen) {
                harmed_.erase(harmed);
                pending_harm_.erase(e.id);
            }
            clear_replica(e.id); rep.gen = e.gen; rep.joined = true;
        }
        if (ent && e.has_meta && (!rep.has_meta || rep.meta.owner != e.meta.owner || rep.meta.k != e.meta.k)) {
            if (rep.has_meta) forget_key(e.id, rep.meta); // it changed hands
            if (e.meta.owner != kNoLink) owned_key_[static_cast<uint32_t>(e.meta.owner) * kMaxOwned + e.meta.k] = e.id;
        }
        if (e.has_meta) { rep.meta = e.meta; rep.has_meta = true; }
        if (!ent && e.has_meta && (e.flags & kFlagVehicle) && e.meta.seat == 0) driven(e.meta.car);
        if (e.has_detail) rep.detail = e.detail;
        if (e.flags & kFlagDead) rep.detail = car_only(rep.detail);
        if (!(e.flags & kFlagVehicle)) {
            rep.detail.known = rep.detail.on = rep.detail.open = 0; rep.detail.tilt_pitch = rep.detail.tilt_roll = 0; rep.detail.steer = 0;
            if (rep.meta.kind != Kind::Ped) rep.meta.look = {}; // (a ped's look is its health)
        }
        MotionSample s;
        s.pos = e.pos; s.vel = e.vel; s.heading = e.heading; s.flags = e.flags;
        s.t_us = h.server_time - static_cast<uint64_t>(e.age_ms) * 1000;
        uint64_t prev_update = rep.valid ? rep.updated_local_us : 0;
        if (rep.valid) {
            if (s.t_us <= rep.sample.t_us) {
                rep.sample.flags = e.flags; // death and details can change without a new movement sample
                rep.updated_local_us = now;
                continue;
            }
            Vec3 before = render_pos(rep, now);
            float heading_before = render_heading(rep, now);
            // How wrong the last sample's prediction was, at this sample's own time.
            const bool jump = (s.flags & kFlagTeleport) || s.t_us - rep.sample.t_us > 1'000'000;
            // (With the connection's whole horizon, whatever this replica's own is now: the
            // measure must not feed on its own result.)
            const float miss = jump ? 0.0f : (predict(rep.sample, s.t_us, cfg_.model, horizon()) - s.pos).length();
            const float gap_s = std::max(static_cast<float>(s.t_us - rep.sample.t_us) * 1e-6f, 0.016f);
            estimate_derivatives(rep.sample, s);
            rep.sample = s;
            if (!jump && cfg_.adaptive_horizon) {
                // Error per second carried forward, against the speed: near 1, carrying it on is
                // no better than holding it still, and it is held sooner.
                rep.err_m += 0.2f * (std::min(miss / gap_s, 50.0f) - rep.err_m);
                const float speed = std::max(s.vel.length(), 1.0f);
                const float q = rep.err_m / speed + std::fabs(s.yaw_rate) / 6.0f + s.acc.length() / 40.0f;
                const float want = std::clamp(1.5f - q, 0.2f, 1.0f);
                rep.horizon_f = want < rep.horizon_f ? want : std::min(want, rep.horizon_f + 0.5f * gap_s); // down at once, back up over two seconds
            }
            walk_on(rep, jump, now);
            Vec3 after = plain_pos(rep, now);
            rep.offset = before - after;
            rep.corrected_m = jump ? 0.0f : rep.offset.length();
            rep.heading_offset = wrap_angle(heading_before - plain_heading(rep, now));
            if (rep.offset.length2() > 25.0f || (s.flags & kFlagTeleport)) { rep.offset = {}; rep.heading_offset = 0; } // a jump: do not glide
        } else {
            rep.valid = true;
            live_.push_back(e.id);
            rep.sample = s;
            rep.offset = {};
            rep.heading_offset = 0;
            walk_on(rep, true, now);
        }
        rep.offset_local_us = now;
        rep.updated_local_us = now;
        if (on_record_) on_record_(e.id, rep, prev_update);
    }
}

} // namespace mp
