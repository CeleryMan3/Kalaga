// Unit and loopback tests. No framework: CHECK counts failures, main returns non-zero on any.
#include "portmap.hpp"
#include "client_core.hpp"
#include "replay.hpp"
#include "server.hpp"
#include "udp.hpp"
#include "world.hpp"
#include "../native/logic.hpp"
#include "../native/model_key.hpp"

#include <algorithm>
#include <clocale>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <random>
#include <set>
#include <sstream>
#include <thread>

#include <sys/wait.h>
#include <unistd.h>

using namespace mp;

static int g_failed = 0, g_checks = 0;

// A directory of our own under the system's temporary one, removed when the tests end.
static std::string temp_dir() {
    static std::string dir;
    if (dir.empty()) {
        std::string t = (std::filesystem::temp_directory_path() / "mp-tests-XXXXXX").string();
        if (::mkdtemp(t.data())) dir = t;
    }
    return dir;
}
static std::string slurp(const std::string& path) { std::ifstream f(path); std::stringstream ss; ss << f.rdbuf(); return ss.str(); }
#define CHECK(x) do { ++g_checks; if (!(x)) { ++g_failed; std::printf("FAILED %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

// What a player lists at one of its indices. The id the server gave it is looked up where it is shown.
struct Key { uint16_t owner; int k; };
static Key entity_id(uint16_t owner, int k) { return {owner, k}; }
static uint16_t sid_of(const ClientCore& c, Key key) { return c.find_owned(key.owner, key.k); }
static const Replica* shown(const ClientCore& c, uint16_t id) {
    const auto& r = c.replicas();
    return id != kNoLink && id < r.size() && r[id].valid ? &r[id] : nullptr;
}
static const Replica* shown(const ClientCore& c, Key key) { return shown(c, sid_of(c, key)); }

static void test_wire() {
    uint8_t b[64];
    Writer w(b, sizeof b);
    w.u8(7); w.u16(0xBEEF); w.u32(0xDEADBEEF); w.u64(0x0123456789ABCDEFull); w.i24(-70000); w.i16(-5); w.f32(1.5f); w.str("abc");
    CHECK(w.ok());
    Reader r(b, w.size());
    CHECK(r.u8() == 7); CHECK(r.u16() == 0xBEEF); CHECK(r.u32() == 0xDEADBEEF); CHECK(r.u64() == 0x0123456789ABCDEFull);
    CHECK(r.i24() == -70000); CHECK(r.i16() == -5); CHECK(r.f32() == 1.5f); CHECK(r.str(8) == "abc");
    CHECK(r.ok() && r.left() == 0);
    r.u8();
    CHECK(!r.ok()); // reading past the end fails, it does not crash
    uint8_t small[2];
    Writer w2(small, sizeof small);
    w2.u32(1);
    CHECK(!w2.ok() && w2.size() == 0);
}

static void test_messages() {
    uint8_t b[kMaxDatagram];
    StateMsg s;
    s.token = 9; s.seq = 5; s.client_time = 111; s.sample_time = 222; s.rel_ack[0] = 3; s.rel_ack[1] = 4; s.rel_ack[2] = 5;
    s.pos = {1234.56f, -789.01f, 12.3f}; s.vel = {10.5f, -3.25f, 0.1f}; s.heading = 1.0f; s.flags = kFlagVehicle;
    s.meta.model = 0x1122334455667788ull; s.meta.model2 = 0xAABBCCDD00112233ull; s.meta.car = 1500; s.meta.seat = 2;
    size_t n = encode(s, 513, b, sizeof b);
    Reader r(b, n);
    Msg t;
    StateMsg d;
    CHECK(parse_header(r, t) && t == Msg::State && r.u16() == 513 && decode(d, r));
    CHECK(d.token == 9 && d.seq == 5 && d.client_time == 111 && d.sample_time == 222 && d.rel_ack[0] == 3 && d.rel_ack[1] == 4 && d.rel_ack[2] == 5 && d.flags == kFlagVehicle);
    CHECK(d.meta == s.meta && r.left() == 0);
    CHECK(d.pos.x == s.pos.x && std::fabs(d.vel.x - 10.5f) < 0.006f && std::fabs(d.heading - 1.0f) < 0.001f);

    Writer w(b, sizeof b);
    SnapshotHeader h;
    h.seq = 1; h.server_time = 5'000'000; h.count = 2; h.you = kYouAuthority;
    encode(h, w);
    EntityRecord e;
    e.id = 42; e.pos = {70000.123f, -65000.5f, -30.02f}; e.vel = {69.4f, -1.0f, 2.0f}; e.heading = -2.5f; e.age_ms = 17;
    e.gen = 5; e.flags = kFlagVehicle | kFlagTeleport;
    encode(e, w);
    EntityRecord em = e; // the same with a description: 20 bytes more
    em.id = 2000; em.meta.owner = 3; em.meta.k = 7; em.has_meta = true; em.meta.kind = Kind::Vehicle; em.meta.model = 0xDEADBEEF12345678ull; em.meta.model2 = 99; em.gen = 7;
    encode(em, w);
    CHECK(w.size() == kSnapshotHeaderSize + 2 * kRecordSize + kMetaSize);
    Reader r2(b, w.size());
    SnapshotHeader hd;
    EntityRecord ed, edm;
    CHECK(parse_header(r2, t) && t == Msg::Snapshot && decode(hd, r2) && hd.count == 2 && hd.you == kYouAuthority && decode(ed, r2) && decode(edm, r2) && r2.left() == 0);
    CHECK(ed.id == 42 && ed.age_ms == 17 && ed.gen == 5 && !ed.has_meta && ed.flags == (kFlagVehicle | kFlagTeleport));
    CHECK(edm.has_meta && edm.meta == em.meta && edm.gen == 7 && is_entity(edm.id) && edm.meta.owner == 3 && edm.meta.k == 7);
    CHECK(std::fabs(ed.pos.x - e.pos.x) < 0.011f && std::fabs(ed.pos.y - e.pos.y) < 0.011f && std::fabs(ed.pos.z - e.pos.z) < 0.021f);
    CHECK(std::fabs(ed.vel.x - e.vel.x) < 0.006f && std::fabs(wrap_angle(ed.heading - e.heading)) < 0.001f);
    // A snapshot whose count does not match its length is refused.
    Reader r3(b, w.size() - 1);
    CHECK(parse_header(r3, t) && decode(hd, r3) && decode(ed, r3) && !decode(edm, r3)); // a record cut short is refused
    Reader r4(b, kSnapshotHeaderSize + kRecordSize + 5);
    CHECK(parse_header(r4, t) && !decode(hd, r4)); // fewer bytes than the count needs
    CHECK(!valid_name("") && !valid_name("has space") && valid_name("Jason_01") && !valid_name(std::string(21, 'a')));
    CHECK(kMaxRecords == 56);
    // The game's model keys: checked against the player key read in the game.
    CHECK(vmp::model_key("player_story000_00") == 0x6B13B6B43F959856ull && vmp::model_key("PLAYER_STORY000_00") == 0x6B13B6B43F959856ull);
    CHECK(vmp::model_key("0x1234") == 0x1234 && vmp::model_key("a_m_y_skater_01") != 0);
    // As many owned entities as one message may carry fit one datagram, and survive the trip.
    EntitiesMsg em2;
    em2.token = 77; em2.sample_time = 123456; em2.count = kMaxEntitiesPerMsg;
    for (int i = 0; i < kMaxEntitiesPerMsg; ++i) {
        OwnedEntity& o = em2.e[i];
        o.k = static_cast<uint8_t>(i); o.gen = static_cast<uint8_t>(i % 16); o.kind = i % 2 ? Kind::Vehicle : Kind::Ped; o.model = 1000 + i; o.model2 = i % 2 ? 5 : 0;
        o.pos = {100.5f + static_cast<float>(i), -20.25f, 3.0f}; o.vel = {1.5f, 0, 0}; o.heading = 0.5f;
    }
    uint8_t big[kMaxDatagram];
    size_t ne = encode(em2, 9, big, sizeof big);
    CHECK(ne > 0 && ne + kSealOverhead <= kMaxDatagram);
    Reader re(big, ne);
    EntitiesMsg dm;
    CHECK(parse_header(re, t) && t == Msg::Entities && re.u16() == 9 && decode(dm, re));
    CHECK(dm.count == kMaxEntitiesPerMsg && dm.e[5].k == 5 && dm.e[5].gen == 5 && dm.e[5].kind == Kind::Vehicle && dm.e[5].model == 1005 && dm.e[5].model2 == 5 && dm.e[4].kind == Kind::Ped);
    CHECK(std::fabs(dm.e[23].pos.x - 123.5f) < 1e-3f && std::fabs(dm.e[1].heading - 0.5f) < 0.001f);
    Reader re2(big, ne - 1); // a list whose count does not match its length is refused
    CHECK(parse_header(re2, t) && re2.u16() == 9 && !decode(dm, re2));
    // The welcome with a saved place, a line of text, a world variable, a goodbye with its reason.
    {
        uint8_t m[512];
        WelcomeMsg wm, wd;
        wm.id = 3; wm.token = 99; wm.tick_rate = 60; wm.server_time = 5; wm.max_street = 24; wm.has_spawn = true; wm.spawn = {1.5f, -2.5f, 3.0f}; wm.spawn_heading = 0.25f;
        Reader rw(m, encode(wm, m, sizeof m));
        CHECK(parse_header(rw, t) && t == Msg::Welcome && decode(wd, rw) && wd.max_street == 24 && wd.has_spawn && wd.spawn.y == -2.5f && wd.spawn_heading == 0.25f && wd.token == 99);
        ReliableMsg rm, rd;
        rm.id = 7; rm.kind = RelKind::Var; rm.name = "weather"; rm.text = std::string(kMaxText, 'x'); rm.value = 42;
        Reader rr(m, encode(rm, m, sizeof m));
        CHECK(parse_header(rr, t) && t == Msg::Reliable && decode(rd, rr) && rd.kind == RelKind::Var && rd.name == "weather" && rd.text.size() == kMaxText && rd.value == 42);
        SetVarMsg sv{5, "time", "12:00:00"}, sd;
        Reader rs(m, encode(sv, 2, m, sizeof m));
        CHECK(parse_header(rs, t) && t == Msg::SetVar && rs.u16() == 2 && decode(sd, rs) && sd.key == "time" && sd.value == "12:00:00");
        SetVarMsg bad{5, "ti me", "x"};
        Reader rb(m, encode(bad, 2, m, sizeof m));
        CHECK(parse_header(rb, t) && rb.u16() == 2 && !decode(sd, rb)); // a key with a space in it
        CHECK(valid_value("a b c") && !valid_value("a\nb") && !valid_value(std::string(kMaxText + 1, 'x')));
        CHECK(parked_k(kParkedK) && !parked_k(0) && is_entity(kEntityBase) && !is_entity(kEntityBase - 1) && !is_entity(kNoLink));
        Meta own; own.kind = Kind::Vehicle; own.owner = 4; own.k = kParkedK;
        CHECK(is_parked(own) && !is_mission(own));
        EntityRecord dr, dd;
        dr.id = 1; dr.flags = kFlagDead | kFlagVehicle;
        Writer wr(m, sizeof m);
        encode(dr, wr);
        Reader rdr(m, wr.size());
        CHECK(decode(dd, rdr) && dd.flags == (kFlagDead | kFlagVehicle));
    }
    // The version answer: 4 bytes any version can read.
    uint8_t v[4];
    CHECK(encode_version_reply(v) == 4 && v[2] == kProtocol && v[3] == kVersionReply && other_version(v, 4) == 0);
    v[2] = static_cast<uint8_t>(kProtocol + 1);
    CHECK(other_version(v, 4) == kProtocol + 1 && other_version(v, 3) == 0);
    CHECK(kSnapshotHeaderSize + kMaxRecords * kRecordSize + kSealOverhead <= kMaxDatagram);
}

static void test_predictor() {
    MotionSample s;
    s.pos = {0, 0, 0}; s.vel = {10, 0, 0}; s.t_us = 1'000'000;
    Vec3 p = predict(s, 1'100'000, Model::Velocity, 0.25f);
    CHECK(std::fabs(p.x - 1.0f) < 1e-4f);
    CHECK(predict(s, 1'100'000, Model::None, 0.25f).x == 0.0f);
    CHECK(std::fabs(predict(s, 3'000'000, Model::Velocity, 0.25f).x - 2.5f) < 1e-4f); // horizon is capped
    CHECK(predict(s, 500'000, Model::Velocity, 0.25f).x == 0.0f);                      // never backwards
    s.acc = {2, 0, 0};
    CHECK(std::fabs(predict(s, 1'100'000, Model::Accel, 0.25f).x - 1.01f) < 1e-4f);
    // A car on a circle of radius 20 m at 10 m/s: the arc model must beat the straight line.
    MotionSample a, b;
    float w = 0.5f, r = 20.0f;
    auto on_circle = [&](float t, MotionSample& m) {
        m.pos = {r * std::sin(w * t), -r * std::cos(w * t), 0};
        m.vel = {r * w * std::cos(w * t), r * w * std::sin(w * t), 0};
        m.heading = w * t;
        m.t_us = static_cast<uint64_t>(t * 1e6f) + 1'000'000;
    };
    on_circle(0.0f, a); on_circle(0.05f, b);
    estimate_derivatives(a, b);
    CHECK(std::fabs(b.yaw_rate - w) < 0.02f);
    MotionSample truth;
    on_circle(0.25f, truth);
    float e_arc = (predict(b, truth.t_us, Model::Auto, 0.25f) - truth.pos).length();
    float e_line = (predict(b, truth.t_us, Model::Velocity, 0.25f) - truth.pos).length();
    CHECK(e_arc < 0.01f && e_line > 5 * e_arc);
}

static void test_crypto() {
    uint8_t cs[32], cp[32], ss[32], sp[32];
    CHECK(random_bytes(cs, 32) && random_bytes(ss, 32));
    x25519_public(cp, cs); x25519_public(sp, ss);
    Session c, s, wrong;
    CHECK(derive_key(c.key, cs, sp, cp, sp, "pw") && derive_key(s.key, ss, cp, cp, sp, "pw"));
    CHECK(same_key(c, s));
    CHECK(derive_key(wrong.key, ss, cp, cp, sp, "other") && !same_key(wrong, c)); // another password, another key
    uint8_t zero[32] = {};
    CHECK(!derive_key(wrong.key, cs, zero, cp, sp, "pw")); // a degenerate public key is refused

    uint8_t msg[40], pkt[128], back[128], pkt2[128];
    for (size_t i = 0; i < sizeof msg; ++i) msg[i] = static_cast<uint8_t>(i);
    size_t n = seal(c, false, msg, sizeof msg, 4, pkt, sizeof pkt);
    CHECK(n == sizeof msg + kSealOverhead);
    CHECK(std::memcmp(pkt, msg, 4) == 0 && std::memcmp(pkt + 12, msg + 4, 36) != 0); // header readable, body not
    CHECK(open(s, false, pkt, n, 4, back, sizeof back) == sizeof msg && std::memcmp(back, msg, sizeof msg) == 0);
    CHECK(open(s, false, pkt, n, 4, back, sizeof back) == 0); // a replay
    size_t n2 = seal(c, false, msg, sizeof msg, 4, pkt2, sizeof pkt2);
    Session s_dir = s;
    CHECK(open(s_dir, true, pkt2, n2, 4, back, sizeof back) == 0); // the other direction's packet
    for (size_t at : {size_t{1}, size_t{5}, size_t{20}, n2 - 1}) { // any changed byte: header, counter, body, mac
        pkt2[at] ^= 1;
        CHECK(open(s, false, pkt2, n2, 4, back, sizeof back) == 0);
        pkt2[at] ^= 1;
    }
    CHECK(open(s, false, pkt2, n2, 4, back, sizeof back) == sizeof msg);
    // Out of order within the window is fine once; far too old is not.
    uint8_t late[128];
    size_t nl = seal(c, false, msg, sizeof msg, 4, late, sizeof late);
    for (int i = 0; i < 70; ++i) { n = seal(c, false, msg, sizeof msg, 4, pkt, sizeof pkt); if (i == 10) CHECK(open(s, false, late, nl, 4, back, sizeof back) == sizeof msg); CHECK(open(s, false, pkt, n, 4, back, sizeof back) == sizeof msg); }
    uint8_t old[128];
    size_t no = seal(c, false, msg, sizeof msg, 4, old, sizeof old);
    for (int i = 0; i < 70; ++i) { n = seal(c, false, msg, sizeof msg, 4, pkt, sizeof pkt); CHECK(open(s, false, pkt, n, 4, back, sizeof back) == sizeof msg); }
    CHECK(open(s, false, old, no, 4, back, sizeof back) == 0);
    uint8_t h[32];
    CHECK(from_hex(to_hex(cp, 32), h, 32) && std::memcmp(h, cp, 32) == 0 && !from_hex("zz", h, 1));
}

// Garbage must never crash the decoders or the client.
static void test_fuzz() {
    std::mt19937_64 rng(1);
    ClientCore core(ClientConfig{}, 1, [](const uint8_t*, size_t) {});
    uint8_t b[256];
    for (int i = 0; i < 200000; ++i) {
        size_t n = rng() % sizeof b;
        for (size_t k = 0; k < n; ++k) b[k] = static_cast<uint8_t>(rng());
        if (n >= 4 && i % 2) { b[0] = kMagic & 0xFF; b[1] = kMagic >> 8; b[2] = kProtocol; b[3] = static_cast<uint8_t>(1 + rng() % kLastMsg); }
        core.on_packet(b, n, 1000);
        // The decoders themselves, on the same noise: they refuse or accept, they never read past the end.
        Reader r1(b, n), r2(b, n), r3(b, n);
        EntitiesMsg em; EntityRecord er; StateMsg sm;
        decode(em, r1); decode(er, r2); decode(sm, r3);
        Reader r4(b, n), r5(b, n), r6(b, n);
        ShotsMsg shots; ChatMsg chat; ProjectileMsg point;
        decode(shots, r4); decode(chat, r5); decode(point, r6);
    }
    CHECK(!core.connected());
}

// A real server and three clients over loopback: join, see each other, clock sync, bad input, leave.
static void test_loopback() {
    ServerConfig sc;
    sc.bind = "127.0.0.1"; sc.port = 0; sc.max_players = 2; sc.password = "letmein";
    Server server(sc);
    CHECK(server.start());
    std::atomic<bool> stop{false};
    std::thread th([&] { server.run(stop); });
    Addr sa;
    parse_addr("127.0.0.1", server.port(), sa);

    struct C { UdpSocket sock; std::unique_ptr<ClientCore> core; int64_t skew; };
    C c[4]; // 0 and 1 play, 2 finds the server full, 3 has the wrong password
    int hits_seen = 0;
    uint16_t hit_shooter = 999, hit_victim = 999;
    for (int i = 0; i < 4; ++i) {
        CHECK(c[i].sock.open("127.0.0.1", 0));
        c[i].skew = (i + 1) * 3'000'000;
        ClientConfig cc;
        cc.name = "p" + std::to_string(i);
        cc.password = i == 3 ? "guess" : "letmein";
        if (i == 0) cc.server_key = server.public_key(); // pinned to the real key: must still connect
        UdpSocket* s = &c[i].sock;
        c[i].core = std::make_unique<ClientCore>(cc, 100 + i, [s, sa](const uint8_t* d, size_t n) { s->send(d, n, sa); });
    }
    uint8_t buf[2048];
    auto pump = [&](int ms, bool send, Vec3 p0, Vec3 p1) {
        uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            for (int i = 0; i < 4; ++i) {
                uint64_t local = now_us() + c[i].skew;
                c[i].core->update(local);
                Addr from;
                for (int n; (n = c[i].sock.recv(buf, sizeof buf, from)) >= 0;) c[i].core->on_packet(buf, static_cast<size_t>(n), local);
                if (send && i < 2) c[i].core->send_state(local, i == 0 ? p0 : p1, {1, 0, 0}, 0, 0);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    c[0].core->set_hit_hook([&](uint16_t shooter, uint16_t victim) { ++hits_seen; hit_shooter = shooter; hit_victim = victim; });
    pump(400, true, {10, 10, 0}, {20, 10, 0});
    CHECK(c[0].core->connected() && c[1].core->connected());
    CHECK(!c[3].core->connected() && !c[3].core->rejected()); // the wrong password gets no answer at all
    CHECK(c[2].core->rejected()); // the server holds two
    CHECK(c[0].core->id() != c[1].core->id());
    const auto& reps = c[0].core->replicas();
    uint16_t other = c[1].core->id();
    CHECK(reps.size() > other && reps[other].valid && reps[other].name == "p1");
    CHECK(std::fabs(reps[other].sample.pos.x - 20.0f) < 0.02f);
    // Clock: both clients agree on server time although their own clocks are 3 s apart.
    CHECK(c[0].core->clock_ready() && c[1].core->clock_ready());
    uint64_t t = now_us();
    int64_t diff = static_cast<int64_t>(c[0].core->server_time(t + c[0].skew)) - static_cast<int64_t>(c[1].core->server_time(t + c[1].skew));
    CHECK(std::llabs(diff) < 2000);
    CHECK(std::llabs(static_cast<int64_t>(c[0].core->server_time(t + c[0].skew)) - static_cast<int64_t>(t)) < 2000);
    // A jump is accepted once (flagged or not: the flag can be lost) and reaches the viewer marked as a jump...
    pump(200, true, {10, 10, 0}, {390, 10, 0});
    CHECK(std::fabs(c[0].core->replicas()[other].sample.pos.x - 390.0f) < 0.02f);
    // ...a second one inside 2 s is refused: the viewer keeps the old place...
    pump(300, true, {10, 10, 0}, {20, 10, 0});
    CHECK(std::fabs(c[0].core->replicas()[other].sample.pos.x - 390.0f) < 0.02f);
    // ...and goes through once the 2 s are over, so a player is never stuck for long.
    pump(2200, true, {10, 10, 0}, {20, 10, 0});
    CHECK(std::fabs(c[0].core->replicas()[other].sample.pos.x - 20.0f) < 0.02f);
    // Shots: player 0 at (10,10) fires along +x and hits player 1 at (20,10); a shot along +y hits nothing;
    // a shot claimed from somewhere the shooter is not is refused.
    {
        auto run = [&](int ms) {
            uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
            while (now_us() < until) {
                for (int i = 0; i < 2; ++i) {
                    uint64_t local = now_us() + c[i].skew;
                    Addr from;
                    for (int n; (n = c[i].sock.recv(buf, sizeof buf, from)) >= 0;) c[i].core->on_packet(buf, static_cast<size_t>(n), local);
                    c[i].core->send_state(local, i == 0 ? Vec3{10, 10, 0} : Vec3{20, 10, 0}, {}, 0, 0);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        };
        c[0].core->send_fire(now_us() + c[0].skew, {10, 10, 0}, {1, 0, 0});
        run(150);
        CHECK(hits_seen == 1 && hit_shooter == c[0].core->id() && hit_victim == other);
        c[0].core->send_fire(now_us() + c[0].skew, {10, 10, 0}, {0, 1, 0});
        run(150);
        c[0].core->send_fire(now_us() + c[0].skew, {290, 10, 0}, {1, 0, 0});
        run(150);
        CHECK(hits_seen == 1);
    }
    // Leaving frees the replica on the other side.
    c[1].core->disconnect();
    pump(400, true, {10, 10, 0}, {20, 10, 0});
    CHECK(!c[0].core->replicas()[other].valid);
    stop = true;
    th.join();
    CHECK(server.stats().violations > 0 && server.stats().rejected > 0);
    CHECK(server.stats().bad_auth > 0 && server.stats().shots == 2 && server.stats().hits == 1);
    CHECK(server.stats().suppressed > 0); // players standing still were not re-sent every tick
}

// Two players on a private server, for the checks below.
struct Rig {
    ServerConfig sc;
    std::unique_ptr<Server> server;
    std::atomic<bool> stop{false};
    std::thread th;
    Addr sa;
    struct C { UdpSocket sock; std::unique_ptr<ClientCore> core; };
    C c[2];
    uint8_t buf[2048];
    std::function<void(const uint8_t*, size_t)> tap; // sees client 0's packets before they leave
    std::mutex log_mu;
    std::vector<std::string> logs; // what the server said
    explicit Rig(int timeout_ms = 5000, const std::function<void(ServerConfig&)>& tweak = {}) {
        sc.bind = "127.0.0.1"; sc.port = 0; sc.max_players = 4; sc.timeout_ms = timeout_ms; sc.interest_radius = 200000;
        sc.remember_after_s = 0; // tests' players stay a moment: they are kept all the same
        sc.log = [this](const std::string& line) { std::lock_guard<std::mutex> lock(log_mu); logs.push_back(line); };
        if (tweak) tweak(sc);
        server = std::make_unique<Server>(sc);
        CHECK(server->start());
        th = std::thread([this] { server->run(stop); });
        parse_addr("127.0.0.1", server->port(), sa);
        for (int i = 0; i < 2; ++i) {
            CHECK(c[i].sock.open("127.0.0.1", 0));
            ClientConfig cc;
            cc.name = "r" + std::to_string(i);
            UdpSocket* s = &c[i].sock;
            Addr a = sa;
            c[i].core = std::make_unique<ClientCore>(cc, 500 + i, [this, i, s, a](const uint8_t* d, size_t n) { if (i == 0 && tap) tap(d, n); s->send(d, n, a); });
        }
    }
    void io(int i, size_t drop_size = 0, bool* dropped = nullptr) {
        uint64_t now = now_us();
        c[i].core->update(now);
        Addr from;
        for (int n; (n = c[i].sock.recv(buf, sizeof buf, from)) >= 0;) {
            if (dropped && !*dropped && static_cast<size_t>(n) == drop_size &&
                buf[3] == static_cast<uint8_t>(Msg::Snapshot)) { *dropped = true; continue; }
            c[i].core->on_packet(buf, static_cast<size_t>(n), now);
        }
    }
    void hold(Vec3 p0, Vec3 p1, Vec3 v0, int ms) {
        uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            for (int i = 0; i < 2; ++i) { io(i); c[i].core->send_state(now_us(), i ? p1 : p0, i ? Vec3{} : v0, 0, 0); }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    const Replica* seen0() {
        const auto& r = c[1].core->replicas();
        uint16_t id = c[0].core->id();
        return id < r.size() && r[id].valid ? &r[id] : nullptr;
    }
    const ServerStats& finish() { stop = true; th.join(); return server->stats(); }
    int logged(const std::string& part) {
        std::lock_guard<std::mutex> lock(log_mu);
        int n = 0;
        for (const std::string& l : logs) if (l.find(part) != std::string::npos) ++n;
        return n;
    }
    // A new session for client i, from the same socket.
    void rejoin(int i, const std::string& name) {
        ClientConfig cc;
        cc.name = name;
        UdpSocket* s = &c[i].sock;
        Addr a = sa;
        c[i].core = std::make_unique<ClientCore>(cc, 9000 + static_cast<uint64_t>(now_us() & 0xFFFF), [s, a](const uint8_t* d, size_t n) { s->send(d, n, a); });
    }
    template <class Id> const Replica* seen(int viewer, Id id) { return shown(*c[viewer].core, id); }
    ~Rig() { if (th.joinable()) { stop = true; th.join(); } }
};

// Protocol 10: a game that is not running (a loading screen), worlds, signals, what scripts
// put in the world (marks, things), and whose harm to another game's ped is heard.
static void test_away_worlds_marks() {
    { // the wire
        Detail d, back;
        d.ped = kPedArmed; d.weapon = 7; d.move = 2 | kMoveEnter; d.ped2 = kPedAway | kPedSwim;
        uint8_t b[64];
        Writer w(b, sizeof b); put_detail(w, d);
        Reader rd(b, w.size());
        CHECK(w.size() == detail_size(d) && get_detail(rd, back) && back == d && !rd.left());
        b[w.size() - 1] = kMoveEnter | kMoveExit; // getting in and out at once is nothing
        Reader bad(b, w.size());
        CHECK(!get_detail(bad, back));
        UseMsg u{9, 3, 17}, ub;
        size_t n = encode(u, 2, b, sizeof b);
        Reader ru(b + kClientPrefix, n - kClientPrefix);
        CHECK(decode(ub, ru) && ub.token == 9 && ub.seq == 3 && ub.mark == 17);
        HarmMsg h{7, 2000, 5, 42, Cause::Vehicle}, hb;
        n = encode(h, 3, b, sizeof b);
        Reader rh(b + kClientPrefix, n - kClientPrefix);
        CHECK(decode(hb, rh) && hb.cause == Cause::Vehicle && hb.total == 42);
        b[n - 1] = 9;
        Reader rh2(b + kClientPrefix, n - kClientPrefix);
        CHECK(!decode(hb, rh2));
        CHECK(signal_key("ev.warp") && !signal_key("event") && !signal_key("warp") && lane_of(RelKind::Mark) == kLaneSession);
    }
    const std::string wf = "/tmp/mp-test-p10-" + std::to_string(now_us()) + ".world";
    Rig r(5000, [&](ServerConfig& c) {
        c.world_file = wf; c.autosave_s = 5; c.authority_radius = 80;
        c.script_text = R"(
            on("start", function()
                log("mark", mark_set(1, "area", 100, 0, 0, 4, "Gate"), mark_set(2, "use", 0, 50, 0, 3, "Door"), mark_set(3, "point", 5, 5, 5), mark_set(99, "point", 0, 0, 0), mark_set(4, "ring", 0, 0, 0))
                car = thing_create("vehicle", 0x5555, 20, 40, 0, 1.5)
                guard = thing_create("ped", "0xABCDEF0123", 22, 40, 0)
                log("things", car ~= nil, guard ~= nil, thing_create("boat", 1, 0, 0, 0) == nil, thing_create("ped", "zz", 0, 0, 0) == nil, #things())
            end)
            on("reach", function(id, m) log("reach", player(id).name, m) end)
            on("use", function(id, m) log("use", player(id).name, m) end)
            on("harm", function(a, o, n, why) log("harm", n, why) end)
            on("join", function(id) if player(id).name == "bad" then return false end end)
            on("command", function(name, rest)
                if name == "only" then log("only", mark_set(5, "point", 1, 2, 3, 1, "Yours", 0, tonumber(rest))) return true end
                if name == "unmark" then mark_clear(1) return true end
                if name == "gone" then log("removed", thing_remove(guard), thing_remove(guard), thing_remove(7)) return true end
                if name == "where" then local p = player(tonumber(rest)) log("where", p.world, p.loading) return true end
                if name == "signal" then log("signal", set_var("ev.cue", "go"), get_var("ev.cue")) return true end
            end)
        )";
    });
    Vec3 pos[2] = {{0, 0, 0}, {12, 0, 0}};
    Meta meta[2];
    uint8_t flags[2]{};
    Detail detail[2];
    OwnedEntity list[2][3];
    int count[2] = {0, 0};
    std::vector<std::pair<std::string, std::string>> vars[2];
    int marked[2] = {0, 0}, damage = 0;
    for (int i = 0; i < 2; ++i) {
        r.c[i].core->set_var_hook([&vars, i](const std::string& k, const std::string& v) { vars[i].push_back({k, v}); });
        r.c[i].core->set_mark_hook([&marked, i](int) { ++marked[i]; });
    }
    r.c[1].core->set_damage_hook([&](uint8_t, int d) { damage += d; });
    uint64_t next_entities = 0;
    auto run = [&](int ms) {
        const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            const uint64_t now = now_us();
            const bool share = now >= next_entities;
            if (share) next_entities = now + 100'000;
            for (int i = 0; i < 2; ++i) {
                r.io(i);
                r.c[i].core->send_state(now, pos[i], {}, 0, flags[i], meta[i], detail[i]);
                if (share && !(flags[i] & kFlagAway)) r.c[i].core->send_entities(now, list[i], count[i]); // a game that is not running lists nothing
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    run(500);
    ClientCore &a = *r.c[0].core, &b = *r.c[1].core;
    CHECK(a.connected() && b.connected() && a.id() == 0 && b.id() == 1 && a.world() == 0);
    CHECK(r.logged("mark true true true false false") == 1 && r.logged("things true true true true 2") == 1);

    // --- marks and things are there for whoever joins ---
    CHECK(a.marks().size() == 3 && b.marks().size() == 3 && marked[0] == 3);
    CHECK(a.marks().count(1) && a.marks().at(1).kind == MarkKind::Area && a.marks().at(1).label == "Gate" && a.marks().at(1).radius == 4 && a.marks().at(1).pos.x == 100);
    CHECK(a.marks().at(2).kind == MarkKind::Use && a.marks().at(3).kind == MarkKind::Point && a.marks().at(3).pos.z == 5);
    uint16_t car = kNoLink, guard = kNoLink;
    for (uint16_t id : a.live()) {
        const Replica& rep = a.replicas()[id];
        if (!is_entity(id) || !rep.has_meta || rep.meta.owner != kNoLink) continue;
        if (rep.meta.kind == Kind::Vehicle && rep.meta.model == 0x5555) car = id;
        if (rep.meta.kind == Kind::Ped && rep.meta.model == 0xABCDEF0123ull) guard = id;
    }
    CHECK(car != kNoLink && guard != kNoLink && is_parked(a.replicas()[car].meta) && !is_parked(a.replicas()[guard].meta) && !is_mission(a.replicas()[guard].meta));
    CHECK(std::fabs(a.replicas()[car].sample.pos.y - 40) < 0.1f && std::fabs(a.replicas()[car].sample.heading - 1.5f) < 0.01f);
    // Walking into the area is said once; the use key counts only inside its mark.
    pos[0] = {99, 0, 0};
    run(1300);
    CHECK(r.logged("reach r0 1") == 1);
    run(1200);
    CHECK(r.logged("reach r0 1") == 1);
    pos[0] = {0, 0, 0};
    run(1200);
    pos[0] = {101, 1, 0};
    run(1200);
    CHECK(r.logged("reach r0 1") == 2);
    a.send_use(2);
    run(200);
    CHECK(r.logged("use r0") == 0);
    pos[0] = {1, 51, 0};
    run(2200); // (a jump this far is taken once in two seconds)
    a.send_use(2); a.send_use(1);
    run(300);
    CHECK(r.logged("use r0 2") == 1 && r.logged("use r0 1") == 0);
    // A mark for one player; a mark and a thing taken away.
    r.server->command("only 1"); r.server->command("unmark"); r.server->command("gone");
    run(400);
    CHECK(r.logged("only true") == 1 && b.marks().count(5) && !a.marks().count(5) && !a.marks().count(1) && !b.marks().count(1));
    CHECK(r.logged("removed true false false") == 1 && !a.replicas()[guard].valid && a.replicas()[car].valid);
    // The script's car is driven off like any car that stands, under the id it had.
    pos[0] = {20, 40, 0}; flags[0] = kFlagVehicle; meta[0].model2 = 0x5555; meta[0].car = car;
    run(400);
    CHECK(a.my_car() == car && r.seen0() && r.seen0()->meta.car == car && !b.replicas()[car].valid);
    flags[0] = 0; meta[0] = {}; pos[0] = {0, 0, 0};
    run(300);

    // --- signals: told to who is here, not kept ---
    r.server->command("signal");
    a.report_mission(MissionSt::Running, 0, false, "Trip", "");
    run(200);
    const std::string first_jump = "1 2 3 1 0 " + std::to_string(a.mission().serial), second_jump = "7 8 9 2 0 " + std::to_string(a.mission().serial);
    CHECK(a.mission().owner == a.id() && a.mission().serial);
    a.set_var("ev.warp", first_jump); // its mission's
    a.set_var("time", "12:00");
    run(400);
    auto had = [&](int who, const char* k, const char* v) { return std::count(vars[who].begin(), vars[who].end(), std::pair<std::string, std::string>{k, v}); };
    CHECK(r.logged("signal true go") == 1 && had(0, "ev.cue", "go") == 1 && had(1, "ev.cue", "go") == 1 && had(1, "ev.warp", first_jump.c_str()) == 1 && had(1, "time", "12:00") == 1);
    r.server->command("vars");
    run(100);
    CHECK(r.logged("1 world variables") == 1);

    // --- a game that is not running ---
    // Player 1 lists a street thing (it is the authority of its own street once it is far
    // away), a mission's actor and the car it left; then its game stops running frames.
    pos[1] = {500, 0, 0};
    run(600);
    CHECK(b.authority());
    auto own = [&](int at, int k, Kind kind, uint64_t model) {
        OwnedEntity& e = list[1][at];
        e = OwnedEntity{};
        e.k = static_cast<uint8_t>(k); e.gen = 1; e.kind = kind; e.model = model; e.pos = {505.0f + static_cast<float>(at), 3, 0};
    };
    own(0, 0, Kind::Ped, 0x100); own(1, kMissionK0, Kind::Ped, 0x6000); own(2, kParkedK, Kind::Vehicle, 0x7000);
    count[1] = 3;
    pos[0] = {420, 0, 0}; // near enough to see, too far to share a street
    run(600);
    const Key street = entity_id(1, 0), actor = entity_id(1, kMissionK0), parked = entity_id(1, kParkedK);
    CHECK(r.seen(0, street) && r.seen(0, actor) && r.seen(0, parked) && a.authority());
    CHECK(a.replicas()[1].valid && !(a.replicas()[1].detail.ped2 & kPedAway));
    detail[1].ped2 = kPedAway; // only the server may say so
    run(200);
    CHECK(!(a.replicas()[1].detail.ped2 & kPedAway));
    detail[1] = {};
    flags[1] = kFlagAway;
    run(1600);
    CHECK(!r.seen(0, street) && r.seen(0, actor) && r.seen(0, parked) && !b.authority());
    CHECK(a.replicas()[1].valid && (a.replicas()[1].detail.ped2 & kPedAway));
    r.server->command("where 1");
    // It moves nowhere while away, whatever its client says, and its detail is not wiped.
    pos[1] = {520, 0, 0};
    run(300);
    CHECK(std::fabs(a.replicas()[1].sample.pos.x - 500) < 0.5f && r.seen(0, actor) && r.seen(0, parked));
    pos[1] = {500, 0, 0};
    // It is not shot while it cannot move, and shoots nobody.
    pos[0] = {490, 0, 0};
    run(300);
    a.send_fire(now_us(), pos[0], {1, 0, 0});
    b.send_fire(now_us(), pos[1], {-1, 0, 0});
    run(300);
    CHECK(damage == 0 && b.health() == 100 && a.health() == 100 && r.logged("where 0 true") == 1);
    // It runs again: the others see so, its street is its own again, and it can be hit.
    flags[1] = 0;
    run(700);
    CHECK(!(a.replicas()[1].detail.ped2 & kPedAway) && r.seen(0, actor) && r.seen(0, parked));
    a.send_fire(now_us(), pos[0], {1, 0, 0});
    run(300);
    CHECK(damage == 20 && b.health() == 80);
    // One who was being shot at when its game stopped is not safe.
    flags[1] = kFlagAway;
    run(300);
    a.send_fire(now_us(), pos[0], {1, 0, 0});
    run(300);
    CHECK(damage == 40);
    flags[1] = 0;
    run(300);

    // --- whose harm is heard ---
    const uint16_t their = sid_of(a, actor);
    a.harm(their, 10, false, Cause::Unknown);
    run(300);
    CHECK(r.logged("harm ") == 0);
    a.harm(their, 10, false, Cause::Melee); // 15 m off: not at arm's length (and the 10 refused before are not owed)
    run(300);
    CHECK(r.logged("harm ") == 0);
    a.harm(their, 10, false, Cause::Vehicle); // not at a wheel
    a.harm(their, 3, false, Cause::Blast);    // no explosion of its own
    run(300);
    CHECK(r.logged("harm ") == 0);
    a.harm(their, 7, false, Cause::Bullet);   // it shot a moment ago
    run(300);
    CHECK(r.logged("harm 7 bullet") == 1);
    pos[0] = {503, 3, 0};
    run(2300); // the shot is long past
    a.harm(their, 5, false, Cause::Bullet);
    run(300);
    CHECK(r.logged("harm 5") == 0);
    a.harm(their, 4, false, Cause::Melee);
    run(300);
    CHECK(r.logged("harm 4 melee") == 1);
    a.send_projectile(1, ShotKind::Flying, 0, 0x77, {505, 3, 0}, {1, 0, 0});
    run(100);
    a.send_projectile(1, ShotKind::Exploded, 2, 0x77, {506, 3, 0}, {});
    run(100);
    a.harm(their, 0, true, Cause::Blast);
    run(300);
    CHECK(r.logged("harm -1 blast") == 1);
    pos[0] = {420, 0, 0};
    run(6000); // (player 1 is whole again: the blast took some of its health too)

    // --- worlds ---
    r.server->command("world r1 5"); r.server->command("world r1 999"); r.server->command("world nobody 1");
    run(500);
    CHECK(r.logged("r1 (player 1) goes to world 5") == 1 && r.logged("world WHO 0-255") == 2 && b.world() == 5 && a.world() == 0);
    // Gone for those it left, and they for it, but still in the session; the car it left stays where it stands.
    CHECK(!a.replicas()[1].valid && a.replicas()[1].joined && a.replicas()[1].name == "r1" && !b.replicas()[0].valid && b.replicas()[0].joined);
    CHECK(!r.seen(0, actor) && b.live().empty());
    uint16_t stood = kNoLink;
    for (uint16_t id : a.live()) if (is_entity(id) && a.replicas()[id].meta.model == 0x7000 && a.replicas()[id].meta.owner == kNoLink) stood = id;
    CHECK(stood != kNoLink);
    count[1] = 2; // (it has no car in the new world)
    run(700);
    CHECK(!a.replicas()[1].valid && !r.seen(0, actor) && b.authority() && a.authority());
    // No shot, no chat barrier: a bullet does not cross, a line of chat does.
    pos[0] = {490, 0, 0};
    run(300);
    const int before = damage;
    a.send_fire(now_us(), pos[0], {1, 0, 0});
    std::vector<std::string> lines;
    b.set_text_hook([&](const std::string& t) { lines.push_back(t); });
    CHECK(a.send_chat("over here"));
    run(400);
    CHECK(damage == before && lines == std::vector<std::string>{"r0: over here"});
    a.set_var("ev.warp", second_jump); // the jump is its own world's; the host's clock is everyone's
    a.set_var("time", "13:00");
    run(300);
    CHECK(had(0, "ev.warp", second_jump.c_str()) == 1 && had(1, "ev.warp", second_jump.c_str()) == 0 && had(1, "time", "13:00") == 1);
    r.server->command("where 1");
    // Together again in world 5: each sees the other, and what the other lists.
    r.server->command("world 0 5");
    run(700);
    CHECK(a.world() == 5 && a.replicas()[1].valid && b.replicas()[0].valid && r.seen(0, actor) && !a.replicas()[stood].valid && r.logged("where 5 false") == 1);
    a.send_fire(now_us(), pos[0], {1, 0, 0});
    run(300);
    CHECK(damage == before + 20);
    // A mark is in a world too: the client is told which, and shows those of its own.
    CHECK(a.marks().at(2).world == 0);

    // --- the world file: saved on the minute with nobody changing a variable; the signal is not in it ---
    run(5200);
    {
        std::ifstream in(wf);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(text.find("mpworld 3\n") == 0 && text.find("player r0 490.000") != std::string::npos && text.find("var time 13:00\n") != std::string::npos && text.find("ev.") == std::string::npos);
        CHECK(text.size() > 6 && text.rfind("\nend 4\n") == text.size() - 7);
    }
    // A script turns a player away at the door; a late joiner is not told an old signal.
    r.rejoin(1, "bad");
    run(400);
    CHECK(!r.c[1].core->connected() && r.c[1].core->rejected() && r.c[1].core->refusal() == Refusal::Script);
    r.rejoin(1, "late");
    std::vector<std::string> keys;
    r.c[1].core->set_var_hook([&](const std::string& k, const std::string&) { keys.push_back(k); });
    run(500);
    CHECK(r.c[1].core->connected() && keys == std::vector<std::string>{"time"} && r.c[1].core->marks().size() == 2 && r.c[1].core->world() == 0);
    const ServerStats& st = r.finish();
    CHECK(st.saves >= 2 && st.harms == 3 && st.harm_refused >= 4 && st.uses == 1 && st.kicks == 0 && st.rejected == 1);

    // --- a world file that was cut short, one that is not ours, one that cannot be read ---
    {
        World w;
        CHECK(w.load(wf) == World::Load::Ok && w.players.count("r0") && w.vars.count("time"));
        std::ifstream in(wf);
        std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        { std::ofstream out(wf, std::ios::trunc); out << text.substr(0, text.size() - 9); } // its last line and a little more are missing
        World cut;
        CHECK(cut.load(wf) == World::Load::Cut && cut.players.count("r0"));
        { std::ofstream out(wf, std::ios::trunc); out << "mpworld 1\nvar a b\n"; } // the older kind had no last line
        World old;
        CHECK(old.load(wf) == World::Load::Ok && old.vars.count("a"));
        { std::ofstream out(wf, std::ios::trunc); out << "hello\n"; }
        CHECK(World{}.load(wf) == World::Load::NotOurs && World{}.load(wf + ".nothing") == World::Load::None);
        ServerConfig sc;
        sc.bind = "127.0.0.1"; sc.port = 0; sc.world_file = "/proc/1/mem"; // there, and not to be read
        Server s(sc);
        CHECK(!s.start() && s.error().find("not") != std::string::npos);
        std::remove(wf.c_str());
    }
}

// One player's mission for everyone: its actors are heard from a player who is not the
// street's authority, what another player's game does to them reaches the owner once, and
// a dead one is seen dead.
static void test_missions() {
    {
        HarmMsg m{7, 2000, 5, 42}, back;
        uint8_t b[64];
        size_t n = encode(m, 3, b, sizeof b);
        Reader rd(b + kClientPrefix, n - kClientPrefix);
        CHECK(decode(back, rd) && back.token == 7 && back.id == m.id && back.gen == 5 && back.total == 42);
        CHECK(mission_k(kMissionK0) && mission_k(kParkedK - 1) && !mission_k(kParkedK) && !mission_k(kMissionK0 - 1));
        CHECK((harm_who(9, 13) & 0x0FFF) == 9 && (harm_who(9, 13) >> 12) == 13);
    }
    Rig r;
    Vec3 pos[2] = {{0, 0, 0}, {30, 0, 0}};
    OwnedEntity list[2][8];
    int count[2] = {0, 0};
    struct Got { int k; uint8_t gen; uint16_t attacker; int amount; int hp; };
    std::vector<Got> got[2];
    for (int i = 0; i < 2; ++i) r.c[i].core->set_harm_hook([&got, i](int k, uint8_t gen, uint16_t attacker, int amount, int hp) { got[i].push_back({k, gen, attacker, amount, hp}); });
    uint64_t next_entities = 0;
    auto run = [&](int ms) {
        uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            const uint64_t now = now_us();
            const bool share = now >= next_entities;
            if (share) next_entities = now + 100'000;
            for (int i = 0; i < 2; ++i) {
                r.io(i);
                r.c[i].core->send_state(now, pos[i], {}, 0, 0);
                if (share) r.c[i].core->send_entities(now, list[i], count[i]);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    run(500);
    CHECK(r.c[0].core->connected() && r.c[1].core->connected());
    const int lo = r.c[0].core->id() < r.c[1].core->id() ? 0 : 1, hi = 1 - lo;
    const uint16_t lo_id = r.c[lo].core->id(), hi_id = r.c[hi].core->id();
    CHECK(r.c[lo].core->authority() && !r.c[hi].core->authority());
    // The one who is not the authority lists a street ped (not heard), two mission peds and a mission car (heard).
    auto set = [&](int at, int k, Kind kind, uint64_t model) {
        OwnedEntity& e = list[hi][at];
        e = OwnedEntity{};
        e.k = static_cast<uint8_t>(k); e.gen = 3; e.kind = kind; e.model = model; e.pos = {pos[hi].x + 2.0f + static_cast<float>(at), 3, 0};
    };
    set(0, 0, Kind::Ped, 0x100);
    set(1, kMissionK0, Kind::Ped, 0x6000);
    set(2, kMissionK0 + 1, Kind::Vehicle, 0x6001);
    set(3, kMissionK0 + 2, Kind::Ped, 0x6002);
    list[hi][2].model2 = 0x77;
    count[hi] = 4;
    run(1600); // longer than the second after which unlisted things are forgotten: these stay
    const Key actor = entity_id(hi_id, kMissionK0), car = entity_id(hi_id, kMissionK0 + 1), second = entity_id(hi_id, kMissionK0 + 2);
    auto sid = [&](Key key) { return sid_of(*r.c[lo].core, key); };
    CHECK(!r.seen(lo, entity_id(hi_id, 0)));
    CHECK(r.seen(lo, actor) && r.seen(lo, actor)->has_meta && r.seen(lo, actor)->meta.model == 0x6000 && r.seen(lo, actor)->meta.kind == Kind::Ped);
    CHECK(r.seen(lo, car) && r.seen(lo, car)->meta.model2 == 0x77 && r.seen(lo, second));
    // The other player's game hurts the actor twice, then a car (nothing), then kills the actor.
    auto shoot = [&] { r.c[lo].core->send_fire(now_us(), pos[lo], {0, 0, 1}); }; // only what the server saw it do is heard
    shoot();
    r.c[lo].core->harm(sid(actor), 30, false, Cause::Bullet);
    run(700); // all five copies have gone out
    CHECK(got[hi].size() == 1 && got[hi][0].k == kMissionK0 && got[hi][0].gen == 3 && got[hi][0].attacker == lo_id && got[hi][0].amount == 30 && got[hi][0].hp == -1);
    shoot();
    r.c[lo].core->harm(sid(actor), 12, false, Cause::Bullet);
    r.c[lo].core->harm(sid(car), 50, false, Cause::Bullet);
    run(700);
    CHECK(got[hi].size() == 2 && got[hi][1].amount == 12);
    shoot();
    r.c[lo].core->harm(sid(actor), 0, true, Cause::Bullet);
    r.c[lo].core->harm(sid(actor), 10, false, Cause::Bullet); // nothing more after a kill
    run(700);
    CHECK(got[hi].size() == 3 && got[hi][2].amount == kHarmKill && got[lo].empty());
    // Its owner's game shows it dead: the others are told.
    CHECK(r.seen(lo, actor) && !(r.seen(lo, actor)->sample.flags & kFlagDead));
    list[hi][1].flags = kFlagDead;
    list[hi][2].flags = kFlagDead; // a car has no such state
    run(300);
    CHECK(r.seen(lo, actor) && (r.seen(lo, actor)->sample.flags & kFlagDead) && r.seen(lo, car) && !(r.seen(lo, car)->sample.flags & kFlagDead));
    shoot();
    r.c[lo].core->harm(sid(second), 5, false, Cause::Bullet);
    run(300);
    CHECK(got[hi].size() == 4 && got[hi][3].k == kMissionK0 + 2 && got[hi][3].amount == 5);
    // From across the map nothing can be done to it.
    pos[lo] = {2000, 0, 0};
    run(400);
    shoot();
    r.c[lo].core->harm(sid(second), 40, false, Cause::Bullet);
    run(700);
    CHECK(got[hi].size() == 4);
    const ServerStats& st = r.finish();
    CHECK(st.harms == 4 && st.violations > 0);
    { // Driving off in the car another player left: the server takes it off that player's list, even if that player never hears of it.
        Rig pk;
        Vec3 at2[2] = {{0, 0, 0}, {20, 0, 0}};
        OwnedEntity theirs;
        theirs.k = static_cast<uint8_t>(kParkedK); theirs.gen = 2; theirs.kind = Kind::Vehicle; theirs.model = 0x4444; theirs.pos = {5, 0, 0};
        Meta taker;
        uint8_t flags = 0;
        uint64_t next_parked = 0;
        auto go = [&](int ms) {
            uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
            while (now_us() < until) {
                for (int i = 0; i < 2; ++i) pk.io(i);
                pk.c[0].core->send_state(now_us(), at2[0], {}, 0, 0);
                uint64_t now = now_us();
                if (now >= next_parked) {
                    next_parked = now + 100'000;
                    pk.c[0].core->send_entities(now, &theirs, 1); // the owner keeps listing it throughout
                }
                pk.c[1].core->send_state(now_us(), at2[1], {}, 0, flags, taker);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        };
        go(600);
        const Key left = entity_id(pk.c[0].core->id(), kParkedK);
        CHECK(pk.seen(1, left) && pk.seen(1, left)->meta.model == 0x4444);
        const uint16_t left_sid = sid_of(*pk.c[1].core, left);
        flags = kFlagVehicle;
        const uint16_t taker_id = pk.c[1].core->id();
        taker.model = 0xAA; taker.model2 = 0x5555; taker.car = left_sid; taker.seat = 0; // not that car's model
        go(220);
        CHECK(is_entity(left_sid) && pk.seen(1, left) && pk.seen(0, taker_id) && pk.seen(0, taker_id)->meta.car != left_sid);
        at2[1] = {6, 0, 0};
        taker.model2 = 0x4444;
        go(1200);
        CHECK(!pk.seen(1, left) && !pk.seen(1, left_sid));
        CHECK(pk.seen(0, taker_id) && pk.seen(0, taker_id)->meta.car == left_sid && pk.c[1].core->my_car() == left_sid); // the same car, under the same id
        theirs.gen = 3; theirs.pos = {60, 0, 0}; // the owner parks another car: heard again
        go(500);
        CHECK(pk.seen(1, left) && std::fabs(pk.seen(1, left)->sample.pos.x - 60.0f) < 0.02f && sid_of(*pk.c[1].core, left) != left_sid);
        theirs.pos = {8, 0, 0}; // the same repeat cannot take the new car, even in reach
        go(350);
        CHECK(pk.seen(1, left) && std::fabs(pk.seen(1, left)->sample.pos.x - 8.0f) < 0.02f);
    }
    { // A server that takes no mission things.
        Rig off(5000, [](ServerConfig& c) { c.mission_entities = false; });
        uint64_t until = now_us() + 700'000;
        OwnedEntity one;
        one.k = static_cast<uint8_t>(kMissionK0); one.kind = Kind::Ped; one.model = 0x6000;
        while (now_us() < until) {
            for (int i = 0; i < 2; ++i) {
                off.io(i);
                off.c[i].core->send_state(now_us(), {static_cast<float>(i) * 20.0f, 0, 0}, {}, 0, 0);
                off.c[i].core->send_entities(now_us(), &one, 1);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(off.c[0].core->connected() && off.c[1].core->connected());
        CHECK(!off.seen(0, entity_id(off.c[1].core->id(), kMissionK0)) && !off.seen(1, entity_id(off.c[0].core->id(), kMissionK0)));
    }
}

// One car, one id: driven, left standing, kept by the server when its owner goes, and
// driven off by someone else. A ped's health is the server's count. The session's mission.
static void test_ids_health_mission() {
    CHECK(lane_of(RelKind::Hit) == kLaneCombat && lane_of(RelKind::Harm) == kLaneCombat && lane_of(RelKind::Text) == kLaneChat && lane_of(RelKind::ChatResult) == kLaneChat);
    CHECK(lane_of(RelKind::PlayerJoined) == kLaneSession && lane_of(RelKind::Mission) == kLaneSession && lane_of(RelKind::Var) == kLaneSession);
    Rig r;
    Vec3 pos[2] = {{0, 0, 0}, {12, 0, 0}};
    Meta meta[2];
    uint8_t flags[2]{};
    OwnedEntity list[2][2];
    int count[2] = {0, 0};
    bool on[2] = {true, true};
    struct Got { int k, amount, hp; };
    std::vector<Got> got;
    r.c[0].core->set_harm_hook([&](int k, uint8_t, uint16_t, int amount, int hp) { got.push_back({k, amount, hp}); });
    int told[2] = {0, 0};
    uint64_t next_entities = 0;
    auto run = [&](int ms) {
        const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            const uint64_t now = now_us();
            const bool share = now >= next_entities;
            if (share) next_entities = now + 100'000;
            for (int i = 0; i < 2; ++i) {
                r.io(i);
                if (!on[i]) continue;
                r.c[i].core->send_state(now, pos[i], {}, 0, flags[i], meta[i]);
                if (share) r.c[i].core->send_entities(now, list[i], count[i]);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    auto hooks = [&] { for (int i = 0; i < 2; ++i) r.c[i].core->set_mission_hook([&told, i](const MissionView&) { ++told[i]; }); };
    hooks();
    run(450);
    CHECK(r.c[0].core->connected() && r.c[1].core->connected());
    const uint16_t a = r.c[0].core->id(), b = r.c[1].core->id();
    CHECK(r.c[0].core->my_car() == kNoLink);
    // Player 0 drives.
    flags[0] = kFlagVehicle; meta[0].model = 0xAA; meta[0].model2 = 0x4444;
    run(300);
    const uint16_t car = r.c[0].core->my_car();
    CHECK(is_entity(car) && r.seen(1, a) && r.seen(1, a)->meta.car == car && !r.seen(1, car));
    // A passenger says which car it sits in: one that is there, and of that model.
    flags[1] = kFlagVehicle; meta[1].model2 = 0x4444; meta[1].seat = 1; meta[1].car = car;
    run(250);
    CHECK(r.seen(0, b) && r.seen(0, b)->meta.car == car && r.seen(0, b)->meta.seat == 1 && r.c[1].core->my_car() == kNoLink);
    meta[1].car = static_cast<uint16_t>(car + 1); // no such car
    run(250);
    CHECK(r.seen(0, b) && r.seen(0, b)->meta.car == kNoLink);
    flags[1] = 0; meta[1] = {};
    // It gets out and lists the car where it stands: the same id.
    flags[0] = 0; meta[0].model2 = 0;
    list[0][0].k = kParkedK; list[0][0].kind = Kind::Vehicle; list[0][0].model = 0x4444; list[0][0].pos = {3, 0, 0};
    count[0] = 1;
    run(400);
    const Key stands = entity_id(a, kParkedK);
    CHECK(r.seen(1, stands) && sid_of(*r.c[1].core, stands) == car && r.c[0].core->my_car() == car && r.seen(1, a) && r.seen(1, a)->meta.car == kNoLink);
    // And back in, and out again: still that id, and nothing left behind in between.
    flags[0] = kFlagVehicle; meta[0].model2 = 0x4444; meta[0].car = car; count[0] = 0;
    run(400);
    CHECK(!r.seen(1, car) && r.seen(1, a) && r.seen(1, a)->meta.car == car && r.c[0].core->my_car() == car);
    flags[0] = 0; meta[0].model2 = 0; meta[0].car = kNoLink; count[0] = 1;
    run(400);
    CHECK(r.seen(1, stands) && sid_of(*r.c[1].core, stands) == car);
    // Its owner goes. The car stays, the server's now.
    r.c[0].core->disconnect();
    on[0] = false;
    run(400);
    CHECK(!r.seen(1, a) && r.seen(1, car) && r.seen(1, car)->meta.owner == kNoLink && r.seen(1, car)->meta.model == 0x4444 && std::fabs(r.seen(1, car)->sample.pos.x - 3.0f) < 0.02f);
    // The other player drives off in it: its id again.
    pos[1] = {4, 0, 0};
    flags[1] = kFlagVehicle; meta[1].model = 0xBB; meta[1].model2 = 0x4444; meta[1].car = car;
    run(400);
    CHECK(r.c[1].core->my_car() == car && !r.seen(1, car));
    // The first one is back and sees it driven, then parked, under the id it always had.
    r.rejoin(0, "back");
    hooks();
    r.c[0].core->set_harm_hook([&](int k, uint8_t, uint16_t, int amount, int hp) { got.push_back({k, amount, hp}); });
    on[0] = true; count[0] = 0;
    run(500);
    CHECK(r.c[0].core->connected() && r.seen(0, b) && r.seen(0, b)->meta.car == car && r.c[0].core->my_car() == kNoLink);
    flags[1] = 0; meta[1].model2 = 0; meta[1].car = kNoLink;
    list[1][0].k = kParkedK; list[1][0].kind = Kind::Vehicle; list[1][0].model = 0x4444; list[1][0].pos = {6, 0, 0};
    count[1] = 1;
    run(400);
    CHECK(r.seen(0, entity_id(b, kParkedK)) && sid_of(*r.c[0].core, entity_id(b, kParkedK)) == car);

    // A ped with its health, as its owner's game counts it.
    OwnedEntity& ped = list[0][0];
    ped = OwnedEntity{};
    ped.k = kMissionK0; ped.kind = Kind::Ped; ped.model = 0x6000; ped.pos = {2, 2, 0};
    ped.look.known = kLookHealth; ped.look.health = 200;
    count[0] = 1;
    run(400);
    const Key actor = entity_id(r.c[0].core->id(), kMissionK0);
    auto health = [&] { const Replica* p = r.seen(1, actor); return p && p->meta.look.known == kLookHealth ? static_cast<int>(p->meta.look.health) : -1; };
    CHECK(health() == 200);
    r.c[1].core->harm(sid_of(*r.c[1].core, actor), 50, false, Cause::Melee);
    run(400);
    CHECK(health() == 150 && got.size() == 1 && got[0].k == kMissionK0 && got[0].amount == 50 && got[0].hp == 150);
    ped.look.health = 180; // its owner's game has not caught up: the count only goes down
    run(400);
    CHECK(health() == 150);
    ped.look.health = 120; // hurt in its own game
    run(400);
    CHECK(health() == 120);
    r.c[1].core->harm(sid_of(*r.c[1].core, actor), 130, false, Cause::Melee);
    run(400);
    CHECK(health() == 0 && r.seen(1, actor) && (r.seen(1, actor)->sample.flags & kFlagDead)); // dead for everyone at once
    CHECK(got.size() == 2 && got[1].amount == kHarmKill && got[1].hp == 0);
    r.c[1].core->harm(sid_of(*r.c[1].core, actor), 10, false, Cause::Melee); // nothing more can be done to it
    run(300);
    CHECK(got.size() == 2);
    count[0] = 0;

    // The mission: one for the session, and only whoever started it is heard.
    CHECK(r.c[1].core->mission().state == MissionSt::None);
    r.c[0].core->report_mission(MissionSt::Running, 1, false, "The Job", "Get to the car");
    run(400);
    const MissionView seen = r.c[1].core->mission();
    CHECK(seen.state == MissionSt::Running && seen.name == "The Job" && seen.goal == "Get to the car" && seen.stage == 1 && !seen.cutscene && seen.owner == r.c[0].core->id());
    CHECK(r.c[0].core->mission().state == MissionSt::Running && told[0] >= 1 && told[1] >= 1);
    r.c[1].core->report_mission(MissionSt::Running, 0, false, "Another", "");
    run(400);
    CHECK(r.c[1].core->mission().name == "The Job" && r.c[0].core->mission().name == "The Job");
    r.c[0].core->report_mission(MissionSt::Running, 2, true, "The Job", "Lose the cops");
    run(400);
    const MissionView cut = r.c[1].core->mission();
    CHECK(cut.stage == 2 && cut.cutscene && cut.goal == "Lose the cops" && cut.state == MissionSt::Running && cut.serial == seen.serial);
    const uint16_t serial = seen.serial;
    r.rejoin(1, "late"); // someone who comes in the middle is told
    hooks();
    run(500);
    CHECK(r.c[1].core->connected() && r.c[1].core->mission().state == MissionSt::Running && r.c[1].core->mission().name == "The Job" && r.c[1].core->mission().serial == serial);
    r.c[0].core->report_mission(MissionSt::Passed, 2, false, "The Job", "");
    run(400);
    CHECK(r.c[1].core->mission().state == MissionSt::Passed && r.c[1].core->mission().serial == serial);
    r.c[1].core->report_mission(MissionSt::Running, 0, false, "Another", "Wait"); // the next one can be anyone's
    run(400);
    CHECK(r.c[0].core->mission().state == MissionSt::Running && r.c[0].core->mission().name == "Another" && r.c[0].core->mission().serial != serial && r.c[0].core->mission().owner == r.c[1].core->id());
    r.c[1].core->disconnect(); // whoever runs it goes: it has failed
    on[1] = false;
    run(400);
    CHECK(r.c[0].core->mission().state == MissionSt::Failed && r.c[0].core->mission().name == "Another");
    r.server->command("mission clear");
    run(300);
    CHECK(r.c[0].core->mission().state == MissionSt::None);
    CHECK(r.logged("mission") >= 3);
    r.finish();
    { // A server that keeps no cars.
        Rig none(5000, [](ServerConfig& c) { c.orphan_car_s = 0; });
        OwnedEntity left;
        left.k = kParkedK; left.kind = Kind::Vehicle; left.model = 0x4444; left.pos = {3, 0, 0};
        bool here = true;
        auto go = [&](int ms) {
            const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
            while (now_us() < until) {
                for (int i = 0; i < 2; ++i) none.io(i);
                if (here) { none.c[0].core->send_state(now_us(), {0, 0, 0}, {}, 0, 0); none.c[0].core->send_entities(now_us(), &left, 1); }
                none.c[1].core->send_state(now_us(), {10, 0, 0}, {}, 0, 0);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        };
        go(500);
        const uint16_t id = sid_of(*none.c[1].core, entity_id(none.c[0].core->id(), kParkedK));
        CHECK(is_entity(id) && none.seen(1, id));
        none.c[0].core->disconnect();
        here = false;
        go(400);
        CHECK(!none.seen(1, id));
    }
}

// An explosion is scored by the server: by distance, once, and only of a thing that flew.
static void test_blast() {
    Rig r;
    Vec3 pos[2] = {{0, 0, 0}, {10, 0, 0}};
    int damage = 0, bursts = 0;
    r.c[1].core->set_damage_hook([&](uint8_t life, int amount) { if (life == r.c[1].core->life()) damage += amount; });
    r.c[1].core->set_shot_hook([&](const Shot& s, uint64_t) { if (s.kind == ShotKind::Exploded) ++bursts; });
    auto run = [&](int ms) {
        const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            for (int i = 0; i < 2; ++i) { r.io(i); r.c[i].core->send_state(now_us(), pos[i], {}, 0, 0); }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    run(500);
    CHECK(r.c[0].core->connected() && r.c[1].core->connected() && r.c[1].core->health() == 100);
    ClientCore& me = *r.c[0].core;
    me.send_projectile(2, ShotKind::Exploded, 0, 0x77, {10, 0, 0}, {}); // it never flew: neither shown nor scored
    run(200);
    CHECK(bursts == 0 && damage == 0 && r.c[1].core->health() == 100);
    me.send_projectile(1, ShotKind::Flying, 0, 0x77, {5, 0, 0}, {20, 0, 0});
    run(100);
    me.send_projectile(1, ShotKind::Exploded, 0, 0x77, {9, 0, 0}, {}); // a metre from the other player: 60 * (1 - 1/6)
    me.send_projectile(1, ShotKind::Exploded, 0, 0x77, {9, 0, 0}, {});
    run(250);
    CHECK(bursts == 1 && damage == 50 && r.c[1].core->health() == 50 && r.c[0].core->health() == 100);
    me.send_projectile(3, ShotKind::Flying, 0, 0x77, {5, 0, 0}, {});
    run(100);
    me.send_projectile(3, ShotKind::Exploded, 0, 0x77, {100, 0, 0}, {}); // far from where it last was
    run(200);
    me.send_projectile(4, ShotKind::Flying, 0, 0x77, {5, 0, 0}, {});
    run(100);
    me.send_projectile(4, ShotKind::Exploded, 0, 0x77, {3, 0, 0}, {}); // out of reach of anyone but its thrower
    run(200);
    CHECK(damage == 50 && r.c[1].core->health() == 50 && r.c[0].core->health() == 100);
    run(900); // two blasts a second are scored
    me.send_projectile(5, ShotKind::Flying, 0, 0x77, {9, 0, 0}, {});
    run(100);
    me.send_projectile(5, ShotKind::Exploded, 0, 0x77, {10, 0, 0}, {}); // on top of it
    run(300);
    CHECK(r.c[1].core->dead() && r.seen(0, r.c[1].core->id()) && (r.seen(0, r.c[1].core->id())->sample.flags & kFlagDead));
    const ServerStats& st = r.finish();
    CHECK(st.blasts == 3 && st.hits == 2);
}

// A full snapshot must not retire a removal that did not fit in it.
static void test_mission_removals_under_budget() {
    Rig r(5000, [](ServerConfig& c) { c.max_client_kbps = min_client_kbps(c.tick_rate); });
    constexpr int n = 20;
    OwnedEntity list[n];
    for (int i = 0; i < n; ++i) {
        list[i].k = static_cast<uint8_t>(kMissionK0 + i);
        list[i].kind = Kind::Ped; list[i].model = 0x6300 + i;
        list[i].pos.x = static_cast<float>(i);
    }
    uint64_t next_share = 0;
    auto run = [&](bool share, int ms) {
        const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            for (int i = 0; i < 2; ++i) {
                r.io(i);
                r.c[i].core->send_state(now_us(), {static_cast<float>(i) * 10.0f, 0, 0}, {}, 0, 0);
            }
            const uint64_t now = now_us();
            if (share && now >= next_share) {
                next_share = now + 100'000;
                r.c[0].core->send_entities(now, list, n);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    run(true, 1000);
    const auto owner = r.c[0].core->id();
    auto seen = [&] {
        int count = 0;
        for (int i = 0; i < n; ++i)
            if (r.seen(1, entity_id(owner, kMissionK0 + i))) ++count;
        return count;
    };
    CHECK(seen() == n);
    run(false, 1750); // gone well before the client's inactivity timeout, with the owner still connected
    CHECK(seen() == 0 && r.c[0].core->connected());
}

// Plain metadata (this player's model) gets the same loss protection as vehicle look.
static void test_metadata_first_copy_lost() {
    Rig r;
    r.hold({}, {10, 0, 0}, {}, 500);
    CHECK(r.seen0() && r.seen0()->has_meta && r.seen0()->meta.model == 0);
    constexpr size_t with_meta = kSealOverhead + kSnapshotHeaderSize + kRecordSize + kMetaSize;
    Meta meta;
    meta.model = 0x8642;
    bool dropped = false;
    const uint64_t until = now_us() + 550'000;
    while (now_us() < until) {
        r.io(0);
        r.io(1, with_meta, &dropped); // only one replica is in this viewer's snapshots
        const uint64_t now = now_us();
        r.c[0].core->send_state(now, {}, {}, 0, 0, meta);
        r.c[1].core->send_state(now, {10, 0, 0}, {}, 0, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    CHECK(dropped);
    CHECK(r.seen0() && r.seen0()->has_meta && r.seen0()->meta.model == meta.model);
}

static void test_sync2_wire() {
    CHECK(kProtocol == 20);
    uint8_t b[kMaxDatagram]{};
    auto read = [&]<typename T>(T& m, size_t n, size_t prefix) {
        Reader r(b + prefix, n - prefix);
        return decode(m, r);
    };
    auto truncated = [&]<typename T>(T& m, size_t n, size_t prefix) {
        for (size_t k = prefix; k < n; ++k) if (read(m, k, prefix)) return false;
        return true;
    };
    Detail d;
    d.ped = kPedAim | kPedArmed | kPedCover | kPedRagdoll; d.yaw = 199; d.pitch = -34;
    d.known = kCarEngine | kCarLights | kCarSiren | kCarHorn | kCarDoors;
    d.on = kCarLights | kCarHorn; d.open = 33;
    VehicleLook look;
    look.known = kLookPaint | kLookBroken | kLookHealth; look.primary = 0x12345678u; look.secondary = 0x87654321u; look.broken = 2; look.health = 630;
    StateMsg state, state_back;
    state.flags = kFlagVehicle; state.meta.model2 = 42; state.meta.look = look; state.detail = d; state.has_detail = true;
    size_t n = encode(state, 1, b, sizeof b);
    CHECK(read(state_back, n, kClientPrefix) && state_back.detail == d && state_back.meta.look == look);
    CHECK(truncated(state_back, n, kClientPrefix) && !read(state_back, n + 1, kClientPrefix));
    state.detail.pitch = 91;
    CHECK(!read(state_back, encode(state, 1, b, sizeof b), kClientPrefix));
    state.detail = d; state.detail.on = kCarDoors;
    CHECK(!read(state_back, encode(state, 1, b, sizeof b), kClientPrefix));
    state.detail = d; state.detail.open = 64;
    CHECK(!read(state_back, encode(state, 1, b, sizeof b), kClientPrefix));
    state.detail = d; state.meta.look.health = kMaxLookHealth + 1;
    CHECK(!read(state_back, encode(state, 1, b, sizeof b), kClientPrefix));
    state.meta.look = look; state.meta.look.broken = 255;
    CHECK(!read(state_back, encode(state, 1, b, sizeof b), kClientPrefix));
    n = encode(StateMsg{}, 1, b, sizeof b);
    CHECK(read(state_back, n, kClientPrefix) && !state_back.has_detail && state_back.detail == Detail{} && state_back.meta.look == VehicleLook{});

    EntitiesMsg list, list_back;
    list.count = 2; list.e[0].k = kMissionK0; list.e[0].detail = d; list.e[0].detail.known = 0; list.e[0].detail.on = list.e[0].detail.open = 0; list.e[0].has_detail = true;
    list.e[1].k = kParkedK; list.e[1].kind = Kind::Vehicle; list.e[1].look = look; list.e[1].has_detail = true;
    n = encode(list, 1, b, sizeof b);
    CHECK(read(list_back, n, kClientPrefix) && list_back.e[0].detail == list.e[0].detail && list_back.e[1].look == look);
    CHECK(truncated(list_back, n, kClientPrefix) && !read(list_back, n + 1, kClientPrefix));
    list.e[1].k = list.e[0].k;
    CHECK(!read(list_back, encode(list, 1, b, sizeof b), kClientPrefix));
    list.count = 255;
    CHECK(encode(list, 1, b, sizeof b) == 0);

    EntityRecord e, record;
    e.id = 2; e.has_meta = e.has_detail = true; e.detail = d; e.meta.model2 = 42; e.meta.look = look;
    Writer w(b, sizeof b); encode(e, w);
    CHECK(w.size() == kRecordSize + kMetaSize + detail_size(d) + look_size(look));
    CHECK(read(record, w.size(), 0) && record.meta.look == look && record.detail == d && truncated(record, w.size(), 0));

    ShotsMsg shots, shots_back;
    shots.count = kMaxShotsPerMsg;
    for (int i = 0; i < shots.count; ++i) {
        Shot& s = shots.shots[i];
        s.shooter = static_cast<uint16_t>(i); s.gen = 7; s.weapon = 0xABCD0000u + static_cast<uint32_t>(i);
        s.origin = {12, -20, 3}; s.dir = {0, 1, 0}; s.reach_dm = 2000;
    }
    Shot& flying = shots.shots[1];
    flying.kind = ShotKind::Flying; flying.pid = 9; flying.reach_dm = 0; flying.dir = {3, 0, -2};
    Shot& burst = shots.shots[2];
    burst.kind = ShotKind::Exploded; burst.pid = 9; burst.aux = 4; burst.reach_dm = 0; burst.dir = {};
    n = encode(shots, b, sizeof b);
    CHECK(n + kSealOverhead <= kMaxDatagram && n == kPrefix + 1 + kMaxShotsPerMsg * kShotSize && read(shots_back, n, kPrefix) && shots_back.count == kMaxShotsPerMsg);
    CHECK(shots_back.shots[0].dir.y == 1 && shots_back.shots[0].weapon == 0xABCD0000u && shots_back.shots[0].kind == ShotKind::Bullet && shots_back.shots[0].origin.y == -20);
    CHECK(shots_back.shots[1].kind == ShotKind::Flying && shots_back.shots[1].pid == 9 && shots_back.shots[1].dir.x == 3 && shots_back.shots[1].dir.z == -2 && shots_back.shots[1].reach_dm == 0);
    CHECK(shots_back.shots[2].kind == ShotKind::Exploded && shots_back.shots[2].aux == 4 && shots_back.shots[2].pid == 9);
    CHECK(truncated(shots_back, n, kPrefix) && !read(shots_back, n + 1, kPrefix));
    b[kPrefix] = 255;
    CHECK(!read(shots_back, n, kPrefix));
    burst.dir = {1, 0, 0}; // where a thing ended carries no velocity
    CHECK(encode(shots, b, sizeof b) == 0);
    burst.dir = {};
    flying.reach_dm = 10; // and only a bullet has a reach
    CHECK(encode(shots, b, sizeof b) == 0);
    flying.reach_dm = 0;
    shots.shots[0].reach_dm = 10;
    n = encode(shots, b, sizeof b);
    CHECK(n > 0);
    b[kPrefix + 1 + kShotSize - 2] = 0; // a bullet that went nowhere
    CHECK(!read(shots_back, n, kPrefix));
    n = encode(shots, b, sizeof b);
    b[kPrefix + 1 + 3] = 9; // a kind there is not
    CHECK(!read(shots_back, n, kPrefix));

    ProjectileMsg projectile{42, 1, 7, ShotKind::Flying, 0, 0xBEEF, {17, -19, 4}, {5, 0, 1}}, projectile_back;
    n = encode(projectile, 1, b, sizeof b);
    CHECK(read(projectile_back, n, kClientPrefix) && projectile_back.token == 42 && projectile_back.pos.y == -19 && projectile_back.pid == 7 && projectile_back.weapon == 0xBEEF && projectile_back.vel.x == 5);
    CHECK(truncated(projectile_back, n, kClientPrefix) && !read(projectile_back, n + 1, kClientPrefix));
    projectile.pid = 0; // every thrown thing has a number
    CHECK(encode(projectile, 1, b, sizeof b) == 0);
    projectile.pid = 7; projectile.kind = ShotKind::Ended; // an end with a velocity
    CHECK(encode(projectile, 1, b, sizeof b) == 0);
    projectile.vel = {}; projectile.aux = 3; // only an explosion has a type
    CHECK(encode(projectile, 1, b, sizeof b) == 0);
    projectile.kind = ShotKind::Exploded;
    n = encode(projectile, 1, b, sizeof b);
    CHECK(read(projectile_back, n, kClientPrefix) && projectile_back.kind == ShotKind::Exploded && projectile_back.aux == 3);
    projectile.pos.x = std::numeric_limits<float>::infinity();
    CHECK(encode(projectile, 1, b, sizeof b) == 0);
    {
        MissionMsg mission{42, 3, static_cast<uint8_t>(static_cast<uint8_t>(MissionSt::Running) | kMissionCut), 2, "The Job", "Reach the docks"}, mission_back;
        n = encode(mission, 1, b, sizeof b);
        CHECK(read(mission_back, n, kClientPrefix) && mission_back.name == "The Job" && mission_back.goal == "Reach the docks" && mission_back.stage == 2 && mission_back.state == mission.state);
        CHECK(truncated(mission_back, n, kClientPrefix) && !read(mission_back, n + 1, kClientPrefix));
        mission.state = 7; // not a state
        CHECK(encode(mission, 1, b, sizeof b) == 0);
        mission.state = 1; mission.name = "two\nlines";
        CHECK(encode(mission, 1, b, sizeof b) == 0);
    }
    const std::string max_line(kMaxChat, 'a');
    ChatMsg chat{42, 3, max_line}, chat_back;
    n = encode(chat, 1, b, sizeof b);
    CHECK(read(chat_back, n, kClientPrefix) && chat_back.text == max_line && chat_back.seq == 3);
    CHECK(truncated(chat_back, n, kClientPrefix) && !read(chat_back, n + 1, kClientPrefix));
    b[kClientPrefix + 8] = 255;
    CHECK(!read(chat_back, n, kClientPrefix));
    CHECK(valid_chat("hi é") && !valid_chat("  ") && !valid_chat("hi\n") && !valid_chat("\xED\xA0\x80") && !valid_chat("\xF4\x90\x80\x80"));
    CHECK(!valid_chat(std::string(kMaxChat + 1, 'a')) && !valid_chat("\xE2\x80\xAE"));
    ReliableMsg hit, hit_back;
    hit.kind = RelKind::Hit; hit.value = 75; hit.damage = 25; hit.life = 3;
    n = encode(hit, b, sizeof b);
    CHECK(read(hit_back, n, kPrefix) && hit_back.damage == 25 && hit_back.life == 3);
    CHECK(truncated(hit_back, n, kPrefix));
    hit.damage = 26;
    CHECK(!read(hit_back, encode(hit, b, sizeof b), kPrefix));
}

static void test_sync2() {
    Rig r(5000, [](ServerConfig& sc) {
        sc.hit_damage = 25; sc.respawn_ms = 750;
        sc.script_text = R"(on("chat", function(who, text)
            if text == "stop" then return false end
            log("chat " .. player(who).name .. " " .. text)
        end))";
    });
    Vec3 pos[2] = {{0, 0, 0}, {10, 0, 0}};
    Detail details[2];
    Meta meta[2];
    uint8_t flags[2]{};
    OwnedEntity list[2];
    list[0].k = kMissionK0; list[0].model = 198; list[0].pos = {6, 5, 0};
    list[1].k = kParkedK; list[1].kind = Kind::Vehicle; list[1].model = 381; list[1].pos = {3, 8, 0};
    bool extra = true;
    OwnedEntity target;
    target.k = kMissionK0; target.model = 817; target.pos = {16, 0, 0};
    uint64_t next_entities = 0;
    size_t shot_sizes[2]{}, traces[2]{}, projectiles[2]{}, bursts[2]{};
    Shot last_burst;
    std::vector<std::string> lines[2];
    int damage = 0, harms = 0;
    std::vector<int> victim_harms;
    r.c[0].core->set_harm_hook([&](int, uint8_t, uint16_t, int, int) { ++harms; });
    r.c[1].core->set_harm_hook([&](int, uint8_t, uint16_t, int amount, int) { victim_harms.push_back(amount); });
    r.c[1].core->set_damage_hook([&](uint8_t life, int amount) { if (life == r.c[1].core->life()) damage += amount; });
    for (int i = 0; i < 2; ++i) {
        r.c[i].core->set_text_hook([&, i](const std::string& line) { lines[i].push_back(line); });
        r.c[i].core->set_shot_hook([&, i](const Shot& shot, uint64_t) {
            if (shot.kind == ShotKind::Bullet) ++traces[i];
            else if (shot.kind == ShotKind::Flying) ++projectiles[i];
            else { ++bursts[i]; last_burst = shot; }
        });
    }
    uint8_t state_buf[128];
    const size_t state_bytes = encode(StateMsg{}, 0, state_buf, sizeof state_buf) + kSealOverhead;
    r.tap = [&](const uint8_t* b, size_t n) {
        if (n >= state_bytes && b[3] == static_cast<uint8_t>(Msg::State)) ++shot_sizes[n > state_bytes];
    };
    auto run = [&](int ms) {
        const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            const uint64_t now = now_us();
            for (int i = 0; i < 2; ++i) {
                r.io(i);
                r.c[i].core->send_state(now, pos[i], {}, 0, flags[i], meta[i], details[i]);
            }
            if (now >= next_entities) {
                next_entities = now + 100'000;
                if (extra) r.c[0].core->send_entities(now, list, 2);
                target.pos = pos[1] + Vec3{6, 0, 0};
                r.c[1].core->send_entities(now, &target, 1);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    details[0].ped = kPedAim | kPedArmed; details[0].yaw = 73; details[0].pitch = 17;
    list[0].detail.ped = kPedRagdoll;
    list[1].detail.known = kCarEngine | kCarDoors; list[1].detail.on = kCarEngine; list[1].detail.open = 8;
    list[1].look.known = kLookPaint | kLookHealth | kLookBroken; list[1].look.primary = 0x44211322; list[1].look.health = 800; list[1].look.broken = 2;
    run(650);
    CHECK(r.c[0].core->connected() && r.c[1].core->connected());
    const uint16_t a = r.c[0].core->id();
    const auto ped = entity_id(a, kMissionK0), car = entity_id(a, kParkedK);
    CHECK(r.seen0() && r.seen0()->detail == details[0]);
    CHECK(r.seen(1, ped) && r.seen(1, ped)->detail == list[0].detail);
    CHECK(r.seen(1, car) && r.seen(1, car)->detail == list[1].detail && r.seen(1, car)->meta.look == list[1].look);
    CHECK(shot_sizes[0] > 5 && shot_sizes[1] >= 1 && shot_sizes[1] <= 3);
    details[0] = {}; list[0].detail = {};
    list[1].detail.open = 0; list[1].look.broken = 0; list[1].look.health = 1000;
    run(350);
    CHECK(r.seen0() && r.seen0()->detail == Detail{} && r.seen(1, ped) && r.seen(1, ped)->detail == Detail{});
    CHECK(r.seen(1, car) && r.seen(1, car)->detail.open == 0 && r.seen(1, car)->meta.look == list[1].look);
    // A ped and a passenger cannot write vehicle controls or paint.
    list[0].detail.known = kCarDoors;
    details[0].known = kCarEngine;
    meta[0].model2 = 42; meta[0].seat = 1; flags[0] = kFlagVehicle;
    run(140);
    CHECK(r.seen(1, ped) && r.seen(1, ped)->detail.known == 0 && r.seen0() && r.seen0()->detail.known == 0);
    list[0].detail = {}; details[0] = {}; meta[0].seat = 0;
    details[0].known = kCarDoors;
    run(250);
    int door_changes = 0;
    uint8_t shown_door = 0;
    r.c[1].core->set_record_hook([&](uint16_t id, const Replica& rep, uint64_t) {
        if (id == a && rep.detail.open != shown_door) { ++door_changes; shown_door = rep.detail.open; }
    });
    const uint64_t door_start = now_us();
    for (int i = 0; i < 18; ++i) {
        details[0].open ^= 1;
        run(15);
    }
    CHECK(door_changes > 0 && door_changes <= 2 + static_cast<int>((now_us() - door_start) / 100'000));
    details[0] = {}; meta[0] = {}; flags[0] = 0;
    run(140);
    r.c[1].core->set_record_hook({});

    r.c[0].core->send_fire(now_us(), pos[0], {10, 0, 0}); // a direction vector may be unnormalized
    r.c[0].core->send_fire(now_us(), pos[0], {1, 0, 0}); // a second trigger at the same instant
    r.c[0].core->send_projectile(1, ShotKind::Flying, 0, 0x77, {5, 0, 0}, {10, 0, 0});
    r.c[0].core->send_projectile(1, ShotKind::Flying, 0, 0x77, {6, 0, 0}, {10, 0, 0}); // too soon after the first
    run(220);
    CHECK(traces[0] == 0 && traces[1] == 1 && projectiles[0] == 0 && projectiles[1] == 1);
    CHECK(r.c[1].core->health() == 75 && damage == 25 && harms == 0);
    r.c[0].core->send_fire(now_us(), {100, 0, 0}, {-1, 0, 0}); // forged origin
    r.c[0].core->send_projectile(2, ShotKind::Flying, 0, 0x77, {300, 0, 0}, {}); // outside the owner's reach
    run(120);
    CHECK(traces[1] == 1 && projectiles[1] == 1 && damage == 25);
    r.c[0].core->send_fire(now_us(), pos[0], {-1, 0, 0}); // a miss is visible too
    run(120);
    CHECK(traces[1] == 2 && damage == 25);
    r.c[0].core->send_projectile(1, ShotKind::Exploded, 3, 0x77, {7, 0, 0}, {});
    r.c[0].core->send_projectile(1, ShotKind::Exploded, 3, 0x77, {7, 0, 0}, {}); // a thing ends once
    r.c[0].core->send_projectile(1, ShotKind::Ended, 0, 0x77, {7, 0, 0}, {});
    run(150);
    CHECK(bursts[1] == 1 && bursts[0] == 0 && last_burst.pid == 1 && last_burst.aux == 3 && last_burst.weapon == 0x77 && last_burst.shooter == r.c[0].core->id());
    pos[1] = {150, 0, 0}; run(350);
    r.c[0].core->send_fire(now_us(), pos[0], {0, 1, 0}); // too far to draw
    run(150);
    CHECK(traces[1] == 2);
    std::vector<ChatEnd> ends; // the sender is told what became of every line
    r.c[0].core->set_chat_end_hook([&](ChatEnd how, int) { ends.push_back(how); });
    CHECK(r.c[0].core->send_chat("stop"));
    run(320);
    CHECK(lines[0].empty() && lines[1].empty());
    CHECK(r.c[0].core->send_chat("too soon"));
    run(750);
    CHECK(lines[0].empty() && lines[1].empty());
    CHECK(r.c[0].core->send_chat("hi players") && !r.c[0].core->send_chat("queued twice"));
    run(400);
    CHECK(lines[0] == std::vector<std::string>{"r0: hi players"} && lines[1] == lines[0] && r.logged("chat r0 hi players") == 1);
    CHECK((ends == std::vector<ChatEnd>{ChatEnd::Refused, ChatEnd::TooFast, ChatEnd::Sent}));

    details[0].ped = kPedArmed;
    run(200);
    flags[0] = kFlagDead;
    run(150);
    CHECK(r.seen0() && (r.seen0()->sample.flags & kFlagDead) && r.seen0()->detail == Detail{});
    flags[0] = 0; details[0] = {};
    run(850);
    CHECK(r.seen0() && !(r.seen0()->sample.flags & kFlagDead) && r.seen0()->detail == Detail{});
    const auto theirs = entity_id(r.c[1].core->id(), kMissionK0);
    r.c[0].core->send_fire(now_us(), pos[0], {0, 0, 1});
    r.c[0].core->harm(sid_of(*r.c[0].core, theirs), 25, false, Cause::Bullet);
    run(250);
    CHECK(victim_harms == std::vector<int>{25});
    r.c[0].core->disconnect();
    extra = false;
    run(250);
    CHECK(!r.seen0() && !r.seen(1, ped) && !r.seen(1, car));
    r.rejoin(0, "rejoined");
    run(380);
    CHECK(r.seen0() && r.seen0()->name == "rejoined" && r.seen0()->detail == Detail{});
    CHECK(!r.seen(1, ped) && !r.seen(1, car));
    CHECK(r.c[0].core->id() == a && r.seen(0, theirs));
    r.c[0].core->send_fire(now_us(), pos[0], {0, 0, 1});
    r.c[0].core->harm(sid_of(*r.c[0].core, theirs), 5, false, Cause::Bullet);
    run(250);
    CHECK((victim_harms == std::vector<int>{25, 5})); // totals belong to a session, not to a slot
    const ServerStats& st = r.finish();
    CHECK(st.shots == 5 && st.hits == 2 && st.blasts == 1 && st.rate_limited >= 3 && st.violations >= 4); // one bullet, one blast
    {
        Rig practice(5000, [](ServerConfig& sc) { sc.hit_damage = 0; });
        int hits = 0, damage_calls = 0;
        practice.c[1].core->set_hit_hook([&](uint16_t, uint16_t) { ++hits; });
        practice.c[1].core->set_damage_hook([&](uint8_t, int) { ++damage_calls; });
        practice.hold({}, {10, 0, 0}, {}, 350);
        practice.c[0].core->send_fire(now_us(), {}, {1, 0, 0});
        practice.hold({}, {10, 0, 0}, {}, 250);
        CHECK(hits == 1 && damage_calls == 0 && practice.c[1].core->health() == 100);
    }
}

// A client with a real session and a server whose clock and packets the test drives.
struct SealedRig {
    static constexpr uint64_t nonce = 957;
    uint64_t now = 5'000'000;
    std::vector<uint8_t> connect;
    std::function<void(const uint8_t*, size_t)> tap;
    ClientCore core{ClientConfig{}, nonce, [this](const uint8_t* data, size_t n) {
        if (data[3] == static_cast<uint8_t>(Msg::Connect)) connect.assign(data, data + n);
        if (tap) tap(data, n);
    }};
    Session session;
    uint8_t plain[kMaxDatagram];
    uint16_t hurt = 0; // what the next snapshots say was lost

    SealedRig() {
        ChallengeMsg challenge;
        challenge.nonce = nonce;
        uint8_t sk[32]{};
        CHECK(random_bytes(sk, sizeof sk));
        x25519_public(challenge.server_pub, sk);
        core.on_packet(plain, encode(challenge, plain, sizeof plain), now);
        Reader rd(connect.data(), connect.size());
        ConnectMsg m;
        Msg type;
        if (!parse_header(rd, type) || type != Msg::Connect || !decode_connect_clear(m, rd)) { CHECK(false); return; }
        CHECK(derive_key(session.key, sk, m.client_pub, m.client_pub, challenge.server_pub, ""));
        WelcomeMsg welcome;
        welcome.id = 2; welcome.token = 3; welcome.server_time = now; welcome.tick_rate = 60;
        deliver(encode(welcome, plain, sizeof plain));
        CHECK(core.connected());
    }
    std::vector<uint8_t> packet(size_t n) {
        uint8_t out[kMaxDatagram];
        size_t len = seal(session, true, plain, n, kPrefix, out, sizeof out);
        return {out, out + len};
    }
    void deliver(const std::vector<uint8_t>& p) { core.on_packet(p.data(), p.size(), now); }
    void deliver(size_t n) { deliver(packet(n)); }
    void join(uint16_t id, uint16_t seq) {
        ReliableMsg j;
        j.id = seq; j.kind = RelKind::PlayerJoined; j.player = id; j.name = "other";
        deliver(encode(j, plain, sizeof plain));
    }
    size_t snapshot(uint32_t seq, uint8_t life, const EntityRecord* records = nullptr, uint8_t count = 0) {
        SnapshotHeader h;
        h.seq = seq; h.life = life; h.health = 40; h.server_time = now; h.count = count; h.hurt = hurt;
        Writer w(plain, sizeof plain);
        encode(h, w);
        for (int i = 0; i < count; ++i) encode(records[i], w);
        return w.size();
    }
};

static void test_reliable_reorder() {
    // The server sends several reliable messages at once and a network may shuffle them:
    // the early ones are kept, everything is applied once and in order.
    SealedRig r;
    std::string got;
    r.core.set_text_hook([&](const std::string& t) { got += t; });
    auto text = [&](uint16_t id, const char* t) {
        ReliableMsg m;
        m.id = id; m.kind = RelKind::Text; m.text = t;
        r.deliver(encode(m, r.plain, sizeof r.plain));
    };
    text(3, "c"); text(2, "b"); text(5, "e"); text(3, "c");
    CHECK(got.empty());
    text(1, "a");
    CHECK(got == "abc");
    text(2, "b"); text(1, "a"); // late repeats
    CHECK(got == "abc");
    text(40, "z"); // too far ahead to keep: the server sends it again
    text(4, "d");
    CHECK(got == "abcde");
    text(6, "f");
    CHECK(got == "abcdef");
}

static void test_hurt_in_snapshots() {
    SealedRig r;
    ClientCore& core = r.core;
    int applied = 0;
    core.set_damage_hook([&](uint8_t life, int amount) {
        CHECK(life == core.life());
        applied += amount;
    });
    auto snapshot = [&](uint32_t seq, uint8_t life, uint16_t hurt) { r.hurt = hurt; r.deliver(r.snapshot(seq, life)); };
    snapshot(1, 255, 0);
    CHECK(applied == 0);
    snapshot(2, 0, 40); // a new life, hurt before we heard of it
    CHECK(applied == 40);
    snapshot(3, 0, 40); // the same sum again: nothing new
    CHECK(applied == 40);
    r.hurt = 50;
    const auto held = r.packet(r.snapshot(4, 0));
    snapshot(6, 0, 60); // 4 and 5 never came, or come later
    r.deliver(held);
    CHECK(applied == 60);
    snapshot(7, 1, 0);
    snapshot(8, 1, 5);
    CHECK(applied == 65);
    { // an event that says damage is a marker: it takes nothing by itself
        ReliableMsg h;
        h.id = 1; h.kind = RelKind::Hit; h.player = 2; h.other = 1; h.value = 80; h.damage = 20; h.life = 1;
        r.deliver(encode(h, r.plain, sizeof r.plain));
        CHECK(applied == 65);
    }
    // A marker that comes over a second late is not shown.
    int markers = 0;
    core.set_hit_hook([&](uint16_t, uint16_t) { markers++; });
    SnapshotHeader clock;
    clock.seq = 9; clock.life = 1; clock.health = 40; clock.hurt = 5;
    clock.echo_client_time = r.now - 20'000; clock.server_time = r.now - 10'000;
    Writer w(r.plain, sizeof r.plain);
    encode(clock, w);
    r.deliver(w.size());
    CHECK(core.clock_ready());
    for (int late = 0; late < 2; ++late) {
        ReliableMsg h;
        char when[12];
        std::snprintf(when, sizeof when, "%08X", static_cast<unsigned>((core.server_time(r.now) / 1000 - (late ? 1500 : 100)) & 0xFFFFFFFFu));
        h.id = static_cast<uint16_t>(2 + late); h.kind = RelKind::Hit; h.player = 2; h.other = 1; h.value = 80; h.damage = 10; h.life = 1; h.name = when;
        r.deliver(encode(h, r.plain, sizeof r.plain));
    }
    CHECK(markers == 1 && core.late_hits() == 1 && applied == 65);
}

static void test_snapshot_wrap_and_expiry() {
    SealedRig r;
    r.join(3, 1);
    EntityRecord npc;
    npc.id = 2000; npc.gen = 1; npc.meta.owner = 3; npc.meta.k = kMissionK0;
    npc.has_meta = true; npc.meta.kind = Kind::Ped; npc.meta.model = 0x435;
    r.deliver(r.snapshot(UINT32_MAX - 1, 1, &npc, 1));
    const auto late = r.packet(r.snapshot(UINT32_MAX, 1, &npc, 1));
    r.deliver(r.snapshot(0, 2));
    CHECK(r.core.life() == 2 && r.core.replicas()[npc.id].valid);
    r.deliver(late);
    CHECK(r.core.life() == 2); // an unseen packet from before the wrap cannot roll it back
    r.core.update(r.now);
    r.now += 15'000'000;
    r.core.update(r.now); // no snapshots at all while the world is loading
    CHECK(!r.core.replicas()[npc.id].valid && r.core.live().empty());
}

static void test_harm_after_many_replicas() {
    SealedRig r;
    constexpr uint16_t first_owner = 3;
    auto id_at = [](int i) { return static_cast<uint16_t>(kEntityBase + 100 + i); };
    uint16_t intro = 0;
    uint32_t snap = 0;
    for (int base = 0; base <= 512; base += 16) {
        r.join(static_cast<uint16_t>(first_owner + base / 16), ++intro);
        EntityRecord records[16];
        const int count = std::min(16, 513 - base);
        for (int i = 0; i < count; ++i) {
            EntityRecord& e = records[i];
            e.id = id_at(base + i); e.gen = 1; e.has_meta = true; e.meta.kind = Kind::Ped; e.meta.model = 0x435;
            e.meta.owner = static_cast<uint16_t>(first_owner + (base + i) / 16); e.meta.k = static_cast<uint8_t>(kMissionK0 + (base + i) % 16);
        }
        r.deliver(r.snapshot(++snap, 1, records, static_cast<uint8_t>(count)));
    }
    int packets = 0;
    HarmMsg latest;
    r.tap = [&](const uint8_t* data, size_t n) {
        uint8_t plain[64];
        if (data[3] != static_cast<uint8_t>(Msg::Harm)) return;
        const size_t len = open(r.session, false, data, n, kClientPrefix, plain, sizeof plain);
        if (len < kClientPrefix) return;
        Reader rd(plain + kClientPrefix, len - kClientPrefix);
        if (decode(latest, rd)) ++packets;
    };
    for (int i = 0; i < 512; ++i) r.core.harm(id_at(i), 1, false, Cause::Melee);
    for (int retry = 0; retry < 5; ++retry) { r.core.update(r.now); r.now += 100'000; }
    CHECK(packets == 512 * 5);
    r.core.harm(id_at(512), 3, false, Cause::Melee);
    r.core.update(r.now);
    CHECK(packets == 512 * 5 + 1 && latest.id == id_at(512) && latest.total == 3);
    r.core.harm(id_at(0), 2, false, Cause::Melee);
    r.core.update(r.now);
    CHECK(packets == 512 * 5 + 2 && latest.id == id_at(0) && latest.total == 3);
}

// A wall the shooter's game saw stops the bullet on the server too, and a body behind cover,
// on the ground or in a seat is not the standing capsule.
static void test_shot_judging() {
    uint8_t b[128];
    FireMsg f, back;
    f.token = 9; f.view_time = 77; f.origin = {1, 2, 3}; f.dir = {0, 1, 0}; f.reach_cm = 123; f.wall = true; f.late_n = 2; f.late[0] = {7, 90}; f.late[1] = {9, 1};
    size_t n = encode(f, 5, b, sizeof b);
    Reader rd(b + kClientPrefix, n - kClientPrefix);
    CHECK(decode(back, rd) && back.reach_cm == 123 && back.token == 9 && back.wall && back.late_n == 2 && back.late[0].id == 7 && back.late[0].by == 90 && back.late[1].id == 9);
    f.reach_cm = 40001;
    n = encode(f, 5, b, sizeof b);
    Reader rd2(b + kClientPrefix, n - kClientPrefix);
    CHECK(!decode(back, rd2));

    Rig r;
    const Vec3 shooter{}, victim{50, 0, 0};
    Detail pose;
    uint8_t vflags = 0;
    Meta vmeta;
    auto run = [&](int ms) {
        uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            r.io(0); r.io(1);
            r.c[0].core->send_state(now_us(), shooter, {}, 0, 0);
            r.c[1].core->send_state(now_us(), victim, {}, 0, vflags, vmeta, pose);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    auto fire = [&](float height, float reach) {
        r.c[0].core->send_fire(now_us(), {0, 0, height}, {1, 0, 0}, reach);
        run(150);
        return r.c[1].core->health();
    };
    run(450);
    CHECK(fire(0, 30.0f) == 100);  // a wall at 30 m: the body at 50 m is behind it
    CHECK(fire(0, 49.2f) == 80);   // the game's ray ended on the body itself
    CHECK(fire(0.6f, 0) == 60);    // no reach given: the whole range, a standing body
    pose.ped = kPedCover; run(300);
    CHECK(fire(0.6f, 0) == 60);    // over the head of one behind cover
    CHECK(fire(-0.5f, 0) == 40);   // and into what still shows
    pose.ped = kPedRagdoll; run(300);
    CHECK(fire(0.3f, 0) == 40);    // over one lying on the ground
    CHECK(fire(-0.7f, 0) == 20);
    const ServerStats& st = r.finish();
    CHECK(st.shots == 7 && st.hits == 4 && st.violations == 0);
}

static void test_shot_across_teleport() {
    Rig r(5000, [](ServerConfig& sc) { sc.fire_range = 90.0f; });
    const Vec3 shooter{50, 0, 0}, before_jump{}, after_jump{200, 0, 0};
    r.hold(shooter, before_jump, {}, 450);
    const uint64_t before = now_us();
    r.c[1].core->send_state(before, before_jump, {}, 0, 0);
    while (now_us() - before < 200'000) {
        r.io(0); r.io(1);
        r.c[0].core->send_state(now_us(), shooter, {}, 0, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    const uint64_t after = now_us();
    r.c[1].core->send_state(after, after_jump, {}, 0, kFlagTeleport);
    r.hold(shooter, after_jump, {}, 45);
    r.c[0].core->send_fire(before + (after - before) / 2, shooter, {1, 0, 0});
    r.hold(shooter, after_jump, {}, 125);
    CHECK(r.c[1].core->health() == 100); // only the interpolation would have put it on the ray

    const Vec3 closer{120, 0, 0};
    r.hold(closer, after_jump, {}, 220);
    r.c[0].core->send_fire(now_us(), closer, {1, 0, 0});
    r.hold(closer, after_jump, {}, 150);
    CHECK(r.c[1].core->health() == 80);
    const ServerStats& st = r.finish();
    CHECK(st.shots == 2 && st.hits == 1);
}

static void test_movement_limits() {
    { // Faster than the limit, in steps small enough to pass a per-packet check: 980 m/s for a second.
        Rig r;
        r.hold({0, 0, 0}, {10, 0, 0}, {}, 400);
        CHECK(r.seen0() != nullptr);
        float x = 0;
        uint64_t t0 = now_us();
        while (now_us() - t0 < 1'000'000) {
            x += 4.9f;
            r.io(0); r.io(1);
            r.c[0].core->send_state(now_us(), {x, 0, 0}, {}, 0, 0);
            r.c[1].core->send_state(now_us(), {10, 0, 0}, {}, 0, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        r.io(1);
        // One jump is allowed in the second; apart from it the player covers no more than the limit (180 m/s) allows.
        CHECK(r.seen0() && r.seen0()->sample.pos.x < x - 300.0f);
        CHECK(r.finish().violations > 50);
    }
    { // The same time stamp twice does not buy a free move: out and straight back is one jump and one refusal.
        Rig r;
        r.hold({0, 0, 0}, {10, 0, 0}, {}, 400);
        uint64_t now = now_us();
        r.c[0].core->send_state(now, {50000, 0, 0}, {}, 0, 0);
        r.c[0].core->send_state(now, {0, 0, 0}, {}, 0, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        r.io(1);
        CHECK(r.seen0() && std::fabs(r.seen0()->sample.pos.x - 50000.0f) < 0.02f && (r.seen0()->sample.flags & kFlagTeleport));
        CHECK(r.finish().violations == 1);
    }
    { // A player whose game stalls (no states for a while) is shown standing at the last place, not running on.
        Rig r;
        r.hold({0, 0, 0}, {10, 0, 0}, {30, 0, 0}, 400);
        uint64_t until = now_us() + 1'200'000;
        while (now_us() < until) { // player 0 is silent; player 1 keeps playing
            r.io(1);
            r.c[1].core->send_state(now_us(), {10, 0, 0}, {}, 0, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        CHECK(r.seen0() && r.seen0()->sample.vel.length() < 0.01f);
        CHECK(r.seen0() && std::fabs(r.c[1].core->render_pos(*r.seen0(), now_us()).x) < 0.5f);
        r.finish();
    }
}

// The Welcome never reaches the client, so it starts the handshake over (and the server, with
// a short timeout, forgets it in between). No key may see the same counter twice, either way.
static void test_handshake_restart() {
    Rig r(500);
    std::vector<std::vector<uint8_t>> connects, welcomes;
    UdpSocket& s = r.c[0].sock;
    Addr a = r.sa;
    ClientConfig cc;
    cc.name = "late";
    ClientCore core(cc, 777, [&](const uint8_t* d, size_t n) {
        if (n > 60 && d[3] == static_cast<uint8_t>(Msg::Connect)) connects.emplace_back(d, d + n);
        s.send(d, n, a);
    });
    const uint64_t until = now_us() + 6'000'000;
    uint8_t b[2048];
    bool got_in = false;
    while (!got_in && now_us() < until) {
        const uint64_t now = now_us();
        core.update(now);
        const bool renewed = connects.size() >= 2 && std::memcmp(connects.front().data() + 20, connects.back().data() + 20, 32) != 0;
        Addr from;
        for (int n; (n = s.recv(b, sizeof b, from)) >= 0;) {
            if (n > 12 && b[3] == static_cast<uint8_t>(Msg::Welcome)) {
                welcomes.emplace_back(b, b + n);
                if (!renewed) continue; // let the fresh handshake's Welcome through as soon as it comes
            }
            core.on_packet(b, static_cast<size_t>(n), now);
            if (core.connected()) { got_in = true; break; }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(got_in);
    auto ctr = [](const std::vector<uint8_t>& p, size_t off) { uint64_t v = 0; std::memcpy(&v, p.data() + off, 8); return v; };
    std::set<std::vector<uint8_t>> keys;
    int reused = 0;
    for (size_t i = 0; i < connects.size(); ++i) {
        keys.insert(std::vector<uint8_t>(connects[i].begin() + 20, connects[i].begin() + 52));
        for (size_t j = i + 1; j < connects.size(); ++j)
            if (ctr(connects[i], 52) == ctr(connects[j], 52) && std::memcmp(connects[i].data() + 20, connects[j].data() + 20, 32) == 0) reused++;
    }
    CHECK(connects.size() > 8 && keys.size() >= 2); // the second attempt used a new key pair
    CHECK(reused == 0);
    std::set<uint64_t> wctr;
    for (const auto& w : welcomes) wctr.insert(ctr(w, 4));
    CHECK(welcomes.size() > 8 && wctr.size() == welcomes.size()); // every Welcome under its own counter
    r.finish();
}


// A client whose address changes mid-session (a NAT rebinding, another network) carries on:
// the server knows the session by its slot and key, not by where packets come from.
static void test_address_change() {
    Rig r;
    r.hold({0, 0, 0}, {10, 0, 0}, {}, 400);
    CHECK(r.seen0() != nullptr);
    uint16_t before = r.c[0].sock.port();
    CHECK(r.c[0].sock.open("127.0.0.1", 0) && r.c[0].sock.port() != before); // a new source port: a new address
    uint64_t t0 = now_us();
    r.hold({5, 0, 0}, {10, 0, 0}, {}, 400);
    CHECK(r.c[0].core->connected() && r.c[1].core->connected());
    CHECK(r.seen0() && std::fabs(r.seen0()->sample.pos.x - 5.0f) < 0.02f); // its states are still accepted...
    CHECK(r.c[0].core->last_recv_us() > t0 + 300'000);                     // ...and the snapshots follow it to the new address
    const ServerStats& st = r.finish();
    CHECK(st.migrations == 1 && st.peak_players == 2);
}

// Someone on the path copies every packet of a player and gets each copy to the server first,
// from an address of their own (the real one then arrives as a replay and is thrown away).
// The session does not follow them: the server asks the new address a question only the
// client can read, a few small packets, and goes on sending to the player.
static void test_address_takeover() {
    Rig r;
    r.hold({0, 0, 0}, {10, 0, 0}, {}, 400);
    CHECK(r.seen0() != nullptr);
    UdpSocket thief;
    CHECK(thief.open("127.0.0.1", 0));
    r.tap = [&](const uint8_t* d, size_t n) { thief.send(d, n, r.sa); };
    uint64_t t0 = now_us();
    r.hold({5, 0, 0}, {10, 0, 0}, {}, 600);
    r.tap = nullptr;
    CHECK(r.c[0].core->connected() && r.c[0].core->last_recv_us() > t0 + 500'000); // the player still hears the server
    CHECK(r.seen0() && std::fabs(r.seen0()->sample.pos.x - 5.0f) < 0.02f);       // and is still seen moving
    int got = 0, bytes = 0;
    uint8_t in[2048];
    Addr from;
    for (int n; (n = thief.recv(in, sizeof in, from)) >= 0;) { got++; bytes += n; }
    CHECK(got >= 1 && got <= 10 && bytes <= got * 48); // the questions, at most ten a second
    const ServerStats& st = r.finish();
    CHECK(st.migrations == 0 && st.peak_players == 2);
}

// The router port-forwarding, against a pretend router on loopback: NAT-PMP, then UPnP
// (with a router that only takes lasting forwardings), then nothing answering at all.
static void test_portmap() {
    auto udp = [](uint16_t& port) {
        int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a);
        socklen_t l = sizeof a; ::getsockname(fd, reinterpret_cast<sockaddr*>(&a), &l);
        port = ntohs(a.sin_port);
        timeval tv{0, 50'000}; ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        return fd;
    };
    std::atomic<bool> stop{false};
    { // NAT-PMP
        uint16_t port = 0;
        int fd = udp(port);
        std::atomic<int> maps{0}, unmaps{0};
        std::thread router([&] {
            while (!stop) {
                uint8_t q[64]; sockaddr_in from{}; socklen_t fl = sizeof from;
                ssize_t n = ::recvfrom(fd, q, sizeof q, 0, reinterpret_cast<sockaddr*>(&from), &fl);
                if (n == 2 && q[1] == 0) { uint8_t a[12] = {0, 128, 0, 0, 0, 0, 0, 1, 203, 0, 113, 7}; ::sendto(fd, a, 12, 0, reinterpret_cast<sockaddr*>(&from), fl); }
                if (n == 12 && q[1] == 1) {
                    uint8_t a[16] = {0, 129, 0, 0, 0, 0, 0, 1};
                    std::memcpy(a + 8, q + 4, 8);
                    (q[8] | q[9] | q[10] | q[11] ? maps : unmaps)++;
                    ::sendto(fd, a, 16, 0, reinterpret_cast<sockaddr*>(&from), fl);
                }
            }
        });
        {
            PortMapper pm;
            PortMapConfig pc;
            pc.port = 30120; pc.pmp_target = "127.0.0.1:" + std::to_string(port); pc.wait_ms = 600;
            PortMapResult r = pm.open(pc);
            CHECK(r.ok && r.method == "NAT-PMP" && r.external_ip == "203.0.113.7" && r.external_port == 30120 && !r.behind_carrier_nat());
            CHECK(pm.renew() && maps == 2);
            pc.map = false; // only looking: nothing is forwarded, the one before is taken down
            PortMapper look;
            PortMapResult l = look.open(pc);
            CHECK(l.ok && l.external_ip == "203.0.113.7" && maps == 2);
        }
        CHECK(unmaps == 1); // gone with the mapper
        stop = true; router.join(); ::close(fd); stop = false;
    }
    { // UPnP: discovery by UDP, the description and the SOAP calls by HTTP
        uint16_t ssdp_port = 0, dead_port = 0;
        int ssdp = udp(ssdp_port), dead = udp(dead_port);
        ::close(dead); // nothing listens there: NAT-PMP gets no answer
        int lst = ::socket(AF_INET, SOCK_STREAM, 0);
        int one = 1; ::setsockopt(lst, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in a{}; a.sin_family = AF_INET; a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ::bind(lst, reinterpret_cast<sockaddr*>(&a), sizeof a); ::listen(lst, 8);
        socklen_t l = sizeof a; ::getsockname(lst, reinterpret_cast<sockaddr*>(&a), &l);
        uint16_t http_port = ntohs(a.sin_port);
        timeval tv{0, 50'000}; ::setsockopt(lst, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        std::atomic<int> adds{0}, dels{0}, refused{0};
        std::string seen_add;
        std::thread router([&] {
            while (!stop) {
                char q[4096]; sockaddr_in from{}; socklen_t fl = sizeof from;
                ssize_t n = ::recvfrom(ssdp, q, sizeof q, 0, reinterpret_cast<sockaddr*>(&from), &fl);
                if (n > 0 && std::string(q, static_cast<size_t>(n)).find("M-SEARCH") == 0) {
                    std::string r = "HTTP/1.1 200 OK\r\nST: urn:schemas-upnp-org:device:InternetGatewayDevice:1\r\nLocation: http://127.0.0.1:" + std::to_string(http_port) + "/desc.xml\r\n\r\n";
                    ::sendto(ssdp, r.data(), r.size(), 0, reinterpret_cast<sockaddr*>(&from), fl);
                }
                int c = ::accept(lst, nullptr, nullptr);
                if (c < 0) continue;
                timeval ct{0, 300'000}; ::setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, &ct, sizeof ct);
                std::string req;
                for (;;) { // headers, then as much body as Content-Length says
                    ssize_t k = ::recv(c, q, sizeof q, 0);
                    if (k <= 0) break;
                    req.append(q, static_cast<size_t>(k));
                    auto h = req.find("\r\n\r\n"), cl = req.find("Content-Length: ");
                    if (h != std::string::npos && (cl == std::string::npos || req.size() >= h + 4 + static_cast<size_t>(std::atoi(req.c_str() + cl + 16)))) break;
                }
                std::string body, status = "200 OK";
                if (req.find("GET /desc.xml") == 0) body = "<root><device><serviceList><service><serviceType>urn:schemas-upnp-org:service:WANIPConnection:1</serviceType><controlURL>/ctl</controlURL></service></serviceList></device></root>";
                else if (req.find("#GetExternalIPAddress") != std::string::npos) body = "<NewExternalIPAddress>100.70.1.2</NewExternalIPAddress>";
                else if (req.find("#AddPortMapping") != std::string::npos) {
                    if (req.find("<NewLeaseDuration>0<") == std::string::npos) { refused++; status = "500 Internal Server Error"; body = "<errorCode>725</errorCode>"; }
                    else { adds++; seen_add = req; }
                } else if (req.find("#DeletePortMapping") != std::string::npos) dels++;
                else status = "404 Not Found";
                std::string r = "HTTP/1.1 " + status + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
                ::send(c, r.data(), r.size(), MSG_NOSIGNAL);
                ::close(c);
            }
        });
        {
            PortMapper pm;
            PortMapConfig pc;
            pc.port = 30121; pc.pmp_target = "127.0.0.1:" + std::to_string(dead_port); pc.ssdp_target = "127.0.0.1:" + std::to_string(ssdp_port); pc.wait_ms = 900;
            PortMapResult r = pm.open(pc);
            CHECK(r.ok && r.method == "UPnP" && r.external_port == 30121 && r.external_ip == "100.70.1.2");
            CHECK(r.behind_carrier_nat()); // 100.64.0.0/10: the provider's NAT
            CHECK(refused == 1 && adds == 1); // the hour was refused, the lasting one taken
            CHECK(seen_add.find("<NewInternalClient>127.0.0.1<") != std::string::npos && seen_add.find("<NewExternalPort>30121<") != std::string::npos &&
                  seen_add.find("<NewProtocol>UDP<") != std::string::npos);
        }
        CHECK(dels == 1);
        PortMapConfig pc;
        pc.port = 30121; pc.pmp_target = "127.0.0.1:" + std::to_string(dead_port); pc.ssdp_target = "127.0.0.1:" + std::to_string(ssdp_port); pc.wait_ms = 900;
        { // The server dies without taking the forwarding down: its watcher process does.
            pid_t child = ::fork();
            if (child == 0) { PortMapper pm; pm.open(pc); ::_exit(0); }
            int st = 0;
            ::waitpid(child, &st, 0);
            for (int i = 0; i < 100 && dels < 2; ++i) std::this_thread::sleep_for(std::chrono::milliseconds(50));
            CHECK(adds == 2 && dels == 2);
        }
        { // No watcher either (a power cut): the record on disk lets the next start remove it.
            std::string state = temp_dir() + "/portmap-30121";
            pc.guard = false; pc.state_file = state;
            pid_t child = ::fork();
            if (child == 0) { PortMapper pm; pm.open(pc); ::_exit(0); }
            int st = 0;
            ::waitpid(child, &st, 0);
            CHECK(adds == 3 && dels == 2 && std::filesystem::exists(state));
            CHECK(PortMapper::cleanup(state, 900) && dels == 3 && !std::filesystem::exists(state));
            CHECK(!PortMapper::cleanup(state, 900) && dels == 3); // nothing on record: nothing asked
            PortMapper pm; // and a clean close leaves no record behind
            CHECK(pm.open(pc).ok && std::filesystem::exists(state));
            pm.close();
            CHECK(dels == 4 && !std::filesystem::exists(state));
        }
        stop = true; router.join(); ::close(ssdp); ::close(lst);
        // Nobody answers either way: a plain failure, with a reason, in a few seconds.
        PortMapper nobody;
        PortMapConfig nc;
        nc.pmp_target = "127.0.0.1:" + std::to_string(dead_port); nc.ssdp_target = "127.0.0.1:" + std::to_string(ssdp_port); nc.wait_ms = 300;
        uint64_t t0 = now_us();
        PortMapResult r = nobody.open(nc);
        CHECK(!r.ok && !r.error.empty() && now_us() - t0 < 3'000'000);
    }
}

// The bytes of one sample of everything that is sent, as one number, beside the protocol it was
// shipped with. Two builds once both said 18 and did not understand each other: the packet had
// changed and the number had not. If this fails, the wire is another one: raise kProtocol and
// ADD a line here. Never change a line: somebody has that build.
struct WirePrint { uint8_t protocol; uint64_t print; };
constexpr WirePrint kWirePrints[] = {
    {19, 0xde6220ddd163b72aull},
    {20, 0xa1d58fba825ffd8aull}, // a Mission event says the epoch of who is told
};
static uint64_t wire_print() {
    uint64_t h = 0xcbf29ce484222325ull;
    const auto mix = [&h](const void* p, size_t n) {
        for (size_t i = 0; i < n; ++i) { h ^= static_cast<const uint8_t*>(p)[i]; h *= 0x100000001b3ull; }
    };
    const auto num = [&](uint64_t v) { uint8_t b[8]; for (int i = 0; i < 8; ++i) b[i] = static_cast<uint8_t>(v >> (8 * i)); mix(b, 8); };
    uint8_t b[kMaxDatagram];
    const auto packet = [&](size_t n) { CHECK(n >= 4); num(n); if (n >= 4) { b[2] = 0; mix(b, n); } }; // (not the number itself)
    const auto key = [](uint8_t (&k)[32], int from) { for (int i = 0; i < 32; ++i) k[i] = static_cast<uint8_t>(from + i); };
    for (size_t v : {kMaxDatagram, kSealOverhead, kPrefix, kClientPrefix, kConnectPrefix, kHelloSize, kMaxName, kMaxText, kMaxRecords, size_t{kMaxEntitiesPerMsg},
                     size_t{kMaxShotsPerMsg}, size_t{kLanes}, size_t{kLastMsg}, size_t{kLastRel}, size_t{kEntityBase}, size_t{kMaxOwned}, size_t{kMaxMarks}, size_t{kAbleCount}}) num(v);

    Detail ped, car;
    ped.ped = kPedAim | kPedArmed | kPedCover; ped.yaw = 33; ped.pitch = -12; ped.ped2 = kPedJump | kPedAway; ped.move = 5; ped.weapon = 0x1234ABCD;
    car.known = 255; car.on = kCarEngine | kCarHorn; car.open = 3; car.tilt_pitch = -7; car.tilt_roll = 9; car.steer = -30;
    VehicleLook look;
    look.known = kLookPaint | kLookHealth | kLookBroken | kLookTyres | kLookWindows | kLookEngine;
    look.broken = 1; look.primary = 0x112233; look.secondary = 0x445566; look.health = 900; look.tyres = 5; look.windows = 6; look.engine = 777;

    packet(encode_version_reply(b));
    packet(encode_hello(0x1122334455667788ull, b, sizeof b));
    ChallengeMsg challenge; challenge.nonce = 1; challenge.cookie = 2; key(challenge.server_pub, 3); packet(encode(challenge, b, sizeof b));
    ConnectMsg connect; connect.nonce = 4; connect.cookie = 5; key(connect.client_pub, 6); connect.name = "Jason_01"; packet(encode(connect, b, sizeof b));
    connect.has_id = true; key(connect.id_pub, 7); for (int i = 0; i < 64; ++i) connect.id_sig[i] = static_cast<uint8_t>(99 + i);
    packet(encode(connect, b, sizeof b));
    WelcomeMsg welcome; welcome.id = 3; welcome.token = 99; welcome.tick_rate = 60; welcome.server_time = 5; welcome.max_street = 24; welcome.has_spawn = true;
    welcome.spawn = {1.5f, -2.5f, 3.0f}; welcome.spawn_heading = 0.25f; packet(encode(welcome, b, sizeof b));
    StateMsg state; state.token = 9; state.seq = 5; state.client_time = 111; state.sample_time = 222; state.rel_ack[0] = 3; state.rel_ack[1] = 4; state.rel_ack[2] = 5;
    state.pos = {1234.5f, -789.0f, 12.25f}; state.vel = {10.5f, -3.25f, 0.5f}; state.heading = 1.0f; state.heard = 130;
    state.meta.model = 0x1122334455667788ull; packet(encode(state, 513, b, sizeof b));
    state.flags = kFlagVehicle; state.meta.model2 = 77; state.meta.car = 1500; state.meta.seat = 2; state.meta.room = 3; state.meta.look = look;
    state.detail = ped; packet(encode(state, 513, b, sizeof b));
    state.detail = car; state.meta.seat = 0; packet(encode(state, 513, b, sizeof b));
    {
        Writer w(b, sizeof b);
        SnapshotHeader s; s.seq = 1; s.server_time = 2; s.echo_client_time = 3; s.hold_us = 4; s.ack_seq = 5; s.car = 1030; s.world = 6; s.epoch = 7; s.ride = 1031; s.seat = 1;
        s.health = 88; s.you = kYouAuthority | kYouCovered; s.life = 9; s.hurt = 10; s.count = 3; encode(s, w);
        EntityRecord e; e.id = 42; e.pos = {700.5f, -650.25f, -30.0f}; e.vel = {69.5f, -1.0f, 2.0f}; e.heading = -2.5f; e.age_ms = 17; e.gen = 5; e.flags = kFlagVehicle | kFlagTeleport;
        encode(e, w);
        e.id = 2000; e.has_meta = e.has_detail = true; e.detail = car; e.meta.owner = 3; e.meta.k = 7; e.meta.kind = Kind::Vehicle; e.meta.model = 11; e.meta.model2 = 12; e.meta.look = look;
        encode(e, w);
        e.id = 2001; e.detail = ped; e.meta = {}; e.meta.kind = Kind::Ped; e.meta.model = 13; e.meta.owner = 4; e.meta.k = 8; e.meta.look.known = kLookHealth; e.meta.look.health = 150;
        encode(e, w);
        packet(w.size());
    }
    EntitiesMsg owned; owned.token = 77; owned.sample_time = 123456; owned.count = 2;
    owned.e[0].k = 1; owned.e[0].gen = 2; owned.e[0].model = 3; owned.e[0].pos = {1, 2, 3}; owned.e[0].vel = {4, 5, 6}; owned.e[0].heading = 0.5f; owned.e[0].flags = kFlagDead;
    owned.e[1].k = 63; owned.e[1].gen = 15; owned.e[1].kind = Kind::Vehicle; owned.e[1].model = 4; owned.e[1].model2 = 5; owned.e[1].has_detail = true; owned.e[1].detail = car; owned.e[1].look = look;
    packet(encode(owned, 9, b, sizeof b));
    const auto event = [](uint8_t kind) {
        ReliableMsg m; m.id = static_cast<uint16_t>(500 + kind); m.kind = static_cast<RelKind>(kind); m.player = 2; m.name = "ab"; m.other = 1040; m.value = 1; m.text = "some text";
        m.damage = 20; m.life = 1; m.hp = 130;
        return m;
    };
    for (uint8_t k = 1; k <= kLastRel; ++k) packet(encode(event(k), b, sizeof b));
    {
        Writer w(b, sizeof b); begin(w, Msg::Reliable); // and all of them in one packet
        for (uint8_t k = 1; k <= kLastRel; ++k) { const ReliableMsg m = event(k); put_reliable(w, m.id, m.kind, m.player, m.name, m.other, m.value, m.text, m.damage, m.life, m.hp); }
        packet(w.size());
    }
    FireMsg fire; fire.token = 1; fire.view_time = 2; fire.origin = {3, 4, 5}; fire.dir = {0, 1, 0}; fire.weapon = 6; packet(encode(fire, 7, b, sizeof b));
    fire.reach_cm = 1234; fire.wall = true; fire.late[0] = {8, 9}; fire.late[1] = {10, 11}; fire.late_n = 2; packet(encode(fire, 7, b, sizeof b));
    ShotsMsg shots; shots.count = 2;
    shots.shots[0].shooter = 1; shots.shots[0].gen = 2; shots.shots[0].weapon = 3; shots.shots[0].origin = {4, 5, 6}; shots.shots[0].dir = {0, 1, 0}; shots.shots[0].reach_dm = 2000;
    shots.shots[1].shooter = 1; shots.shots[1].gen = 2; shots.shots[1].kind = ShotKind::Flying; shots.shots[1].pid = 9; shots.shots[1].weapon = 3; shots.shots[1].origin = {4, 5, 6}; shots.shots[1].dir = {3, 0, -2};
    packet(encode(shots, b, sizeof b));
    ProjectileMsg thrown; thrown.token = 1; thrown.seq = 2; thrown.pid = 3; thrown.weapon = 5; thrown.pos = {6, 7, 8}; thrown.vel = {9, 10, 11}; thrown.from = {1, 2, 3}; thrown.age_ms = 400;
    packet(encode(thrown, 7, b, sizeof b));
    thrown.kind = ShotKind::Exploded; thrown.aux = 4; thrown.vel = {}; packet(encode(thrown, 7, b, sizeof b));
    packet(encode(ChatMsg{1, 2, "hello"}, 7, b, sizeof b));
    packet(encode(SetVarMsg{1, "time", "12:00:00"}, 7, b, sizeof b));
    packet(encode(HarmMsg{1, 1040, 3, 250, Cause::Blast}, 7, b, sizeof b));
    packet(encode(UseMsg{1, 2, 3, 4}, 7, b, sizeof b));
    packet(encode(AnswerMsg{Answered::Projectile, 2, 1}, b, sizeof b));
    packet(encode(LookMsg{1, {2, 3, 4}, {5, 6, 7}, true}, b, sizeof b));
    packet(encode(SawMsg{1, 2, Sight::Wall}, 7, b, sizeof b));
    packet(encode(MissionMsg{1, 2, 3, 4, "name", "goal"}, 7, b, sizeof b));
    Ready can; can.kind = ClientKind::Game; can.off = true; can.build = 1; can.on = 2; can.can = 3; can.lost = 4; can.proven = 5; can.faults = 6; can.last_fault = 7;
    packet(encode(ReadyMsg{1, 2, can}, 7, b, sizeof b));
    packet(encode_token(Msg::Disconnect, 5, b, sizeof b));
    packet(encode_reject(Refusal{2}, "why", b, sizeof b));
    packet(encode_bye(1, Bye{2}, b, sizeof b));
    packet(encode_path_check(1, 2, b, sizeof b));
    packet(encode_path_reply(7, 1, 2, b, sizeof b));
    packet(encode_client_token(Msg::Disconnect, 7, 1, b, sizeof b));
    // And how a packet is sealed: the key two ends agree on, what stays readable, where the counter goes.
    uint8_t mine[32], his[32], my_pub[32], his_pub[32], plain[40], sealed[128];
    key(mine, 1); key(his, 101); x25519_public(my_pub, mine); x25519_public(his_pub, his);
    for (int i = 0; i < 40; ++i) plain[i] = static_cast<uint8_t>(i);
    Session session;
    CHECK(derive_key(session.key, mine, his_pub, my_pub, his_pub, "pw"));
    for (bool from_server : {false, true}) { const size_t n = seal(session, from_server, plain, sizeof plain, kPrefix, sealed, sizeof sealed); CHECK(n == sizeof plain + kSealOverhead); mix(sealed, n); }
    return h;
}
static void test_wire_print() {
    const uint64_t now = wire_print();
    const WirePrint& last = kWirePrints[std::size(kWirePrints) - 1];
    for (size_t i = 1; i < std::size(kWirePrints); ++i) CHECK(kWirePrints[i - 1].protocol < kWirePrints[i].protocol);
    CHECK(last.protocol == kProtocol && last.print == now);
    if (last.protocol == kProtocol && last.print != now) std::printf("  the wire changed: raise kProtocol to %d and add {%d, 0x%016llxull} to kWirePrints\n", kProtocol + 1, kProtocol + 1, static_cast<unsigned long long>(now));
    else if (last.protocol != kProtocol) std::printf("  kProtocol is %d: add {%d, 0x%016llxull} to kWirePrints\n", kProtocol, kProtocol, static_cast<unsigned long long>(now));
}

// Another protocol version gets a 4-byte answer naming ours (only to a full-size packet),
// and the client turns that answer into something it can report. Noise does not hurt the server.
static void test_version_and_noise() {
    Rig r;
    r.hold({0, 0, 0}, {10, 0, 0}, {}, 300);
    UdpSocket raw;
    CHECK(raw.open("127.0.0.1", 0));
    uint8_t pkt[kHelloSize] = {static_cast<uint8_t>(kMagic & 0xFF), static_cast<uint8_t>(kMagic >> 8), static_cast<uint8_t>(kProtocol + 1), 1};
    raw.send(pkt, sizeof pkt, r.sa);
    raw.send(pkt, 10, r.sa); // too short to be answered
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    uint8_t in[64];
    Addr from;
    int n = raw.recv(in, sizeof in, from);
    CHECK(n == 4 && in[2] == kProtocol && in[3] == kVersionReply);
    CHECK(raw.recv(in, sizeof in, from) < 0);
    static_assert(kProtocol == 20);
    pkt[2] = 19; // the build before this one: its missions say no epoch, so it is told to update, not let in
    raw.send(pkt, sizeof pkt, r.sa);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    n = raw.recv(in, sizeof in, from);
    CHECK(n == 4 && in[2] == kProtocol && in[3] == kVersionReply);
    ClientCore core(ClientConfig{}, 5, [](const uint8_t*, size_t) {});
    CHECK(core.server_protocol() == 0);
    in[2] = static_cast<uint8_t>(kProtocol + 1);
    core.on_packet(in, 4, 1000);
    CHECK(core.server_protocol() == kProtocol + 1);
    // 20000 packets of noise with a valid header, every type and slot: nothing breaks, nobody is dropped.
    std::mt19937_64 rng(7);
    uint8_t junk[1400];
    for (int i = 0; i < 20000; ++i) {
        size_t len = 4 + rng() % 1300;
        for (size_t k = 0; k < len; ++k) junk[k] = static_cast<uint8_t>(rng());
        junk[0] = kMagic & 0xFF; junk[1] = kMagic >> 8; junk[2] = kProtocol; junk[3] = static_cast<uint8_t>(1 + rng() % 14);
        if (len > 6) { junk[4] = static_cast<uint8_t>(rng() % 4); junk[5] = 0; }
        raw.send(junk, len, r.sa);
        if (i % 500 == 0) { r.io(0); r.io(1); r.c[0].core->send_state(now_us(), {0, 0, 0}, {}, 0, 0); r.c[1].core->send_state(now_us(), {10, 0, 0}, {}, 0, 0); std::this_thread::sleep_for(std::chrono::milliseconds(2)); }
    }
    r.hold({1, 0, 0}, {10, 0, 0}, {}, 300);
    CHECK(r.c[0].core->connected() && r.c[1].core->connected() && r.seen0() && std::fabs(r.seen0()->sample.pos.x - 1.0f) < 0.02f);
    const ServerStats& st = r.finish();
    CHECK(st.wrong_version == 3 && st.bad_packets > 1000 && st.peak_players == 2 && st.migrations == 0);
}

// One server on every address: an IPv6 client and an IPv4 client meet on it.
static void test_ipv6() {
    UdpSocket probe;
    if (!probe.open("::1", 0)) { std::printf("note: this machine has no IPv6 loopback, the IPv6 test is skipped\n"); return; }
    ServerConfig sc;
    sc.port = 0; sc.max_players = 4; sc.interest_radius = 200000; // bind "": IPv4 and IPv6
    Server server(sc);
    CHECK(server.start());
    std::atomic<bool> stop{false};
    std::thread th([&] { server.run(stop); });
    Addr a6, a4;
    CHECK(parse_endpoint("[::1]:" + std::to_string(server.port()), a6) && !a6.v4());
    CHECK(parse_endpoint("127.0.0.1:" + std::to_string(server.port()), a4) && a4.v4());
    CHECK(parse_endpoint("localhost:" + std::to_string(server.port()), a4)); // names resolve too
    Addr bad;
    CHECK(!parse_endpoint("::1:30120", bad) && !parse_endpoint("1.2.3.4", bad) && !parse_endpoint("1.2.3.4:0", bad));
    CHECK(parse_addr("127.0.0.1", server.port(), a4));
    UdpSocket s6, s4;
    CHECK(s6.open("::", 0) && s4.open("127.0.0.1", 0));
    ClientConfig c6, c4;
    c6.name = "six"; c4.name = "four";
    ClientCore k6(c6, 61, [&](const uint8_t* d, size_t n) { s6.send(d, n, a6); });
    ClientCore k4(c4, 41, [&](const uint8_t* d, size_t n) { s4.send(d, n, a4); });
    uint8_t b[2048];
    uint64_t until = now_us() + 500'000;
    while (now_us() < until) {
        uint64_t now = now_us();
        Addr from;
        k6.update(now); k4.update(now);
        for (int n; (n = s6.recv(b, sizeof b, from)) >= 0;) k6.on_packet(b, static_cast<size_t>(n), now);
        for (int n; (n = s4.recv(b, sizeof b, from)) >= 0;) k4.on_packet(b, static_cast<size_t>(n), now);
        k6.send_state(now, {6, 0, 0}, {}, 0, 0);
        k4.send_state(now, {4, 0, 0}, {}, 0, 0);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(k6.connected() && k4.connected());
    const auto& r6 = k6.replicas();
    const auto& r4 = k4.replicas();
    CHECK(r6.size() > k4.id() && r6[k4.id()].valid && r6[k4.id()].name == "four" && std::fabs(r6[k4.id()].sample.pos.x - 4.0f) < 0.02f);
    CHECK(r4.size() > k6.id() && r4[k6.id()].valid && r4[k6.id()].name == "six" && std::fabs(r4[k6.id()].sample.pos.x - 6.0f) < 0.02f);
    stop = true;
    th.join();
}

// Shared street life: of two players close together only the lower slot's game is heard;
// what it lists reaches the other with a description, what it stops listing goes, an index
// used again is a new thing, and a player who moves away gets a street of its own.
static void test_entities() {
    Rig r;
    Vec3 pos[2] = {{0, 0, 0}, {50, 0, 0}};
    Meta meta[2];
    OwnedEntity list[2][kMaxOwned];
    int count[2] = {0, 0};
    auto run = [&](int ms) {
        uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            for (int i = 0; i < 2; ++i) {
                r.io(i);
                r.c[i].core->send_state(now_us(), pos[i], {}, 0, 0, meta[i]);
                r.c[i].core->send_entities(now_us(), list[i], count[i]);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    run(500);
    CHECK(r.c[0].core->connected() && r.c[1].core->connected());
    const int lo = r.c[0].core->id() < r.c[1].core->id() ? 0 : 1, hi = 1 - lo;
    const uint16_t lo_id = r.c[lo].core->id(), hi_id = r.c[hi].core->id();
    CHECK(r.c[lo].core->authority() && !r.c[hi].core->authority());
    for (int k = 0; k < 3; ++k) {
        OwnedEntity& e = list[lo][k];
        e.k = static_cast<uint8_t>(k); e.kind = k == 2 ? Kind::Vehicle : Kind::Ped; e.model = 0x1000 + static_cast<uint64_t>(k); e.model2 = k == 2 ? 0x77 : 0;
        e.pos = {pos[lo].x + 10.0f + static_cast<float>(k), 5, 0}; e.vel = {1, 0, 0}; e.heading = 1.0f;
    }
    count[lo] = 3;
    list[hi][0].model = 0x9999; list[hi][0].pos = pos[hi]; // the one who is not the authority lists something too: ignored
    count[hi] = 1;
    meta[lo].model = 0xAA; meta[lo].model2 = 0xBB; meta[lo].seat = 1;
    run(400);
    auto at = [&](int viewer, auto id) -> const Replica* { return shown(*r.c[viewer].core, id); };
    for (int k = 0; k < 3; ++k) {
        const Replica* e = at(hi, entity_id(lo_id, k));
        CHECK(e && e->has_meta && e->meta.model == 0x1000 + static_cast<uint64_t>(k) && e->meta.kind == (k == 2 ? Kind::Vehicle : Kind::Ped));
        CHECK(e && std::fabs(e->sample.pos.x - list[lo][k].pos.x) < 0.02f && std::fabs(e->sample.vel.x - 1.0f) < 0.01f);
    }
    CHECK(at(hi, entity_id(lo_id, 2)) && at(hi, entity_id(lo_id, 2))->meta.model2 == 0x77 && (at(hi, entity_id(lo_id, 2))->sample.flags & kFlagVehicle));
    CHECK(!at(lo, entity_id(hi_id, 0)));                       // the other game's street is not heard
    CHECK(!at(lo, entity_id(lo_id, 0)));                       // and nobody is sent its own
    const Replica* p = at(hi, lo_id);                          // a player's description travels the same way
    CHECK(p && p->has_meta && p->meta.model == 0xAA && p->meta.model2 == 0xBB && p->meta.seat == 0 && p->meta.kind == Kind::Player); // (on foot and on its way into no car: a seat means nothing)
    meta[lo].model2 = 0;                                       // out of the car
    run(200);
    CHECK(at(hi, lo_id) && at(hi, lo_id)->meta.model2 == 0);
    // Index 1 is no longer listed: gone on the other side well inside two seconds.
    list[lo][1] = list[lo][2];
    count[lo] = 2;
    run(1400);
    CHECK(at(hi, entity_id(lo_id, 0)) && !at(hi, entity_id(lo_id, 1)) && at(hi, entity_id(lo_id, 2)));
    // Index 0 is used again for something else: the viewer gets a new thing, not the old one moved.
    const uint16_t old_sid = sid_of(*r.c[hi].core, entity_id(lo_id, 0));
    list[lo][0].gen = 1; list[lo][0].model = 0x2000; list[lo][0].pos = {pos[lo].x + 30, 0, 0};
    run(300);
    const Replica* again = at(hi, entity_id(lo_id, 0));
    CHECK(again && sid_of(*r.c[hi].core, entity_id(lo_id, 0)) != old_sid && !shown(*r.c[hi].core, old_sid) && again->has_meta && again->meta.model == 0x2000 && std::fabs(again->sample.pos.x - list[lo][0].pos.x) < 0.02f);
    // Something listed far from its owner is refused.
    list[lo][1] = list[lo][0];
    list[lo][1].k = 5; list[lo][1].pos = {pos[lo].x + 5000, 0, 0};
    count[lo] = 3;
    run(300);
    CHECK(!at(hi, entity_id(lo_id, 5)));
    count[lo] = 2;
    // The car a player left is heard from anyone, authority or not, and from anywhere.
    list[hi][1] = OwnedEntity{};
    list[hi][1].k = kParkedK; list[hi][1].kind = Kind::Vehicle; list[hi][1].model = 0x4444; list[hi][1].pos = {5000, 0, 0};
    count[hi] = 2;
    run(400);
    const Replica* parked = at(lo, entity_id(hi_id, kParkedK));
    CHECK(parked && parked->has_meta && parked->meta.kind == Kind::Vehicle && parked->meta.model == 0x4444 && std::fabs(parked->sample.pos.x - 5000.0f) < 0.02f);
    CHECK(!at(lo, entity_id(hi_id, 0))); // the rest of its list is still not heard
    // A long list goes out in several datagrams, and all of it arrives.
    for (int k = 10; k < 60; ++k) {
        OwnedEntity& e = list[lo][2 + (k - 10)];
        e = OwnedEntity{};
        e.k = static_cast<uint8_t>(k); e.kind = Kind::Ped; e.model = 0x3000 + static_cast<uint64_t>(k); e.pos = {pos[lo].x + static_cast<float>(k), 8, 0};
    }
    list[lo][52] = OwnedEntity{}; // and only a car may stand at the parked index
    list[lo][52].k = kParkedK; list[lo][52].kind = Kind::Ped; list[lo][52].model = 0x5555; list[lo][52].pos = pos[lo];
    count[lo] = 53;
    run(600);
    int long_seen = 0;
    for (int k = 10; k < 60; ++k) { const Replica* e = at(hi, entity_id(lo_id, k)); long_seen += e && e->has_meta && e->meta.model == 0x3000 + static_cast<uint64_t>(k); }
    CHECK(long_seen == 50 && r.c[lo].core->max_street() == kMissionK0);
    CHECK(!at(hi, entity_id(lo_id, kParkedK)));
    count[lo] = 2;
    // The second player walks off (a jump here): it becomes the authority of its own street and is heard.
    pos[hi] = {300, 0, 0};
    list[hi][0].pos = {305, 0, 0};
    run(900);
    CHECK(r.c[hi].core->authority() && r.c[lo].core->authority());
    CHECK(at(lo, entity_id(hi_id, 0)) && at(lo, entity_id(hi_id, 0))->meta.model == 0x9999);
    // And back: it gives way again and its street is removed for the other.
    pos[hi] = {40, 0, 0};
    list[hi][0].pos = {45, 0, 0};
    run(2600);
    CHECK(!r.c[hi].core->authority() && !at(lo, entity_id(hi_id, 0)));
    CHECK(at(lo, entity_id(hi_id, kParkedK))); // its street went, its parked car stays
    // The owner leaves: its entities go with it, and whoever takes its slot is a new player.
    uint8_t lo_gen = at(hi, lo_id) ? at(hi, lo_id)->gen : 9;
    r.c[lo].core->disconnect();
    count[lo] = 0;
    ClientConfig cc;
    cc.name = "again";
    UdpSocket* s = &r.c[lo].sock;
    Addr a = r.sa;
    r.c[lo].core = std::make_unique<ClientCore>(cc, 900, [s, a](const uint8_t* d, size_t n) { s->send(d, n, a); });
    run(900);
    CHECK(r.c[lo].core->connected() && r.c[lo].core->id() == lo_id);
    CHECK(!at(hi, entity_id(lo_id, 0)) && !at(hi, entity_id(lo_id, 2)));
    const Replica* back = at(hi, lo_id);
    CHECK(back && back->name == "again" && back->gen != lo_gen && back->has_meta && back->meta.model == 0xAA);
    const ServerStats& st = r.finish();
    CHECK(st.peak_entities >= 3 && st.entity_msgs > 50 && st.entity_records > 10 && st.violations > 0);
    { // A server that takes fewer street things from each player says so, and holds to it.
        Rig small(5000, [](ServerConfig& c) { c.max_street = 2; });
        Vec3 at2[2] = {{0, 0, 0}, {50, 0, 0}};
        uint64_t until = now_us() + 700'000;
        while (now_us() < until) {
            for (int i = 0; i < 2; ++i) {
                small.io(i);
                small.c[i].core->send_state(now_us(), at2[i], {}, 0, 0);
                OwnedEntity three[3];
                for (int k = 0; k < 3; ++k) { three[k].k = static_cast<uint8_t>(k); three[k].kind = Kind::Ped; three[k].model = 0x700 + static_cast<uint64_t>(k); three[k].pos = {at2[i].x + 3.0f + static_cast<float>(k), 2, 0}; }
                small.c[i].core->send_entities(now_us(), three, 3);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        const int slo = small.c[0].core->id() < small.c[1].core->id() ? 0 : 1, shi = 1 - slo;
        const uint16_t sid = small.c[slo].core->id();
        CHECK(small.c[0].core->max_street() == 2 && small.c[1].core->max_street() == 2);
        CHECK(small.seen(shi, entity_id(sid, 0)) && small.seen(shi, entity_id(sid, 1)) && !small.seen(shi, entity_id(sid, 2)));
    }
}

// Wrong passwords from one address pause that address only: someone else still gets in.
static void test_join_limiter() {
    UdpSocket probe;
    if (!probe.open("::1", 0)) { std::printf("note: no IPv6 loopback, the join limiter test is skipped\n"); return; }
    ServerConfig sc;
    sc.port = 0; sc.max_players = 4; sc.password = "letmein";
    Server server(sc);
    CHECK(server.start());
    std::atomic<bool> stop{false};
    std::thread th([&] { server.run(stop); });
    Addr a6, a4;
    CHECK(parse_endpoint("[::1]:" + std::to_string(server.port()), a6) && parse_endpoint("127.0.0.1:" + std::to_string(server.port()), a4));
    struct G { UdpSocket sock; std::unique_ptr<ClientCore> core; };
    G guess[16]; // 16 guessers on 127.0.0.1: 64 wrong Connects a second
    for (int i = 0; i < 16; ++i) {
        CHECK(guess[i].sock.open("127.0.0.1", 0));
        ClientConfig cc;
        cc.name = "g" + std::to_string(i); cc.password = "guess" + std::to_string(i);
        UdpSocket* s = &guess[i].sock;
        guess[i].core = std::make_unique<ClientCore>(cc, 700 + i, [s, a4](const uint8_t* d, size_t n) { s->send(d, n, a4); });
    }
    UdpSocket s6;
    CHECK(s6.open("::", 0));
    ClientConfig good;
    good.name = "friend"; good.password = "letmein";
    ClientCore k6(good, 61, [&](const uint8_t* d, size_t n) { s6.send(d, n, a6); });
    uint8_t b[2048];
    uint64_t start = now_us();
    while (now_us() - start < 900'000) {
        uint64_t now = now_us();
        Addr from;
        for (auto& g : guess) {
            g.core->update(now);
            for (int n; (n = g.sock.recv(b, sizeof b, from)) >= 0;) g.core->on_packet(b, static_cast<size_t>(n), now);
        }
        if (now - start > 300'000) { // the friend arrives while the guessing is under way
            k6.update(now);
            for (int n; (n = s6.recv(b, sizeof b, from)) >= 0;) k6.on_packet(b, static_cast<size_t>(n), now);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(k6.connected());
    stop = true;
    th.join();
    // 10 a second are judged from that address, the rest are not even looked at.
    CHECK(server.stats().bad_auth >= 10 && server.stats().bad_auth <= 22);
}

// Health is the server's: hits take it, at none the player is dead for everyone and cannot
// shoot, and comes back after the respawn time. A death in a player's own game counts too.
static void test_health() {
    Rig r(5000, [](ServerConfig& c) { c.hit_damage = 50; c.respawn_ms = 400; c.regen_after_ms = 0; c.regen_per_s = 10; });
    Vec3 p[2] = {{10, 10, 0}, {20, 10, 0}};
    uint8_t flags[2] = {0, 0};
    auto run = [&](int ms) {
        uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            for (int i = 0; i < 2; ++i) { r.io(i); r.c[i].core->send_state(now_us(), p[i], {}, 0, flags[i]); }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    run(400);
    CHECK(r.c[0].core->connected() && r.c[1].core->connected() && r.c[1].core->health() == 100 && !r.c[1].core->dead());
    const uint16_t id0 = r.c[0].core->id(), id1 = r.c[1].core->id();
    r.c[0].core->send_fire(now_us(), p[0], {1, 0, 0});
    run(150);
    CHECK(r.c[1].core->health() == 50 && !r.c[1].core->dead() && r.c[0].core->health() == 100);
    run(1300); // unhurt, it mends: a second or two's worth
    CHECK(r.c[1].core->health() >= 60 && r.c[1].core->health() <= 80);
    r.c[0].core->send_fire(now_us(), p[0], {1, 0, 0});
    run(100);
    r.c[0].core->send_fire(now_us(), p[0], {1, 0, 0});
    run(150);
    CHECK(r.c[1].core->dead() && r.c[1].core->health() == 0);
    CHECK(r.seen(0, id1) && (r.seen(0, id1)->sample.flags & kFlagDead)); // the others see it dead
    r.c[1].core->send_fire(now_us(), p[1], {-1, 0, 0}); // the dead do not shoot
    run(150);
    CHECK(r.c[0].core->health() == 100);
    run(500); // the respawn time is over
    CHECK(!r.c[1].core->dead() && r.c[1].core->health() == 100 && r.seen(0, id1) && !(r.seen(0, id1)->sample.flags & kFlagDead));
    // Player 0 dies in its own game: dead for everyone for as long as its game says so.
    flags[0] = kFlagDead;
    run(200);
    CHECK(r.c[0].core->dead() && r.seen(1, id0) && (r.seen(1, id0)->sample.flags & kFlagDead));
    run(600);
    CHECK(r.c[0].core->dead());
    flags[0] = 0;
    run(300);
    CHECK(!r.c[0].core->dead() && r.c[0].core->health() == 100 && r.seen(1, id0) && !(r.seen(1, id0)->sample.flags & kFlagDead));
    const ServerStats& st = r.finish();
    CHECK(st.deaths == 2 && st.hits == 3 && st.shots == 3);
}

// The console: the list of players, a line of text to everyone, kick (not let back in at
// once), ban (kept in a file, read again by the next run), unban.
// A shot goes out twice: the server counts it once, and still hears it when the first copy is lost.
static void test_fire_twice() {
    Rig r(5000, [](ServerConfig& c) { c.hit_damage = 30; c.regen_after_ms = 60000; });
    Vec3 p[2] = {{10, 10, 0}, {20, 10, 0}};
    auto run = [&](int ms) {
        uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            for (int i = 0; i < 2; ++i) { r.io(i); r.c[i].core->send_state(now_us(), p[i], {}, 0, 0); }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    run(400);
    CHECK(r.c[0].core->connected() && r.c[1].core->health() == 100);
    r.c[0].core->send_fire(now_us(), p[0], {1, 0, 0});
    run(200);
    CHECK(r.c[1].core->health() == 70); // both copies arrived: one hit
    r.c[0].core->lose_next(1);
    r.c[0].core->send_fire(now_us(), p[0], {1, 0, 0});
    run(200);
    CHECK(r.c[1].core->health() == 40); // the first was lost: the second is the shot
    const ServerStats& st = r.finish();
    CHECK(st.shots == 2 && st.hits == 2 && st.rate_limited == 0);
}

static void test_admin() {
    const std::string ban_file = temp_dir() + "/bans";
    {
        Rig r(5000, [&](ServerConfig& c) { c.ban_file = ban_file; });
        std::vector<std::string> texts;
        r.c[0].core->set_text_hook([&](const std::string& t) { texts.push_back(t); });
        r.hold({0, 0, 0}, {10, 0, 0}, {}, 400);
        CHECK(r.c[0].core->connected() && r.c[1].core->connected());
        const uint16_t id1 = r.c[1].core->id();
        r.server->command("players");
        r.server->command("say hello there");
        r.server->command("nonsense");
        r.hold({0, 0, 0}, {10, 0, 0}, {}, 300);
        CHECK(r.logged("2 of 4 players") == 1 && r.logged(" r0  127.0.0.1") == 1 && r.logged(" r1  127.0.0.1") == 1 && r.logged("unknown command 'nonsense'") == 1);
        CHECK(r.logged("r0 joined") == 1 && r.logged("r1 joined") == 1);
        CHECK(texts.size() == 1 && texts[0] == "hello there");
        r.server->command("kick r1");
        r.hold({0, 0, 0}, {10, 0, 0}, {}, 300);
        CHECK(r.c[1].core->closed() && r.c[1].core->bye() == Bye::Kicked && !r.seen(0, id1) && r.logged("kicked r1") == 1);
        r.rejoin(1, "r1");
        r.hold({0, 0, 0}, {10, 0, 0}, {}, 600);
        CHECK(!r.c[1].core->connected() && r.c[0].core->connected()); // not for a minute
        r.server->command("unban 127.0.0.1"); // lifts that too
        r.hold({0, 0, 0}, {10, 0, 0}, {}, 700);
        CHECK(r.c[1].core->connected());
        r.server->command("ban r1");
        r.hold({0, 0, 0}, {10, 0, 0}, {}, 300);
        CHECK(r.c[1].core->closed() && r.c[1].core->bye() == Bye::Banned);
        r.rejoin(1, "other_name"); // the address is banned, not the name
        r.hold({0, 0, 0}, {10, 0, 0}, {}, 600);
        CHECK(!r.c[1].core->connected() && r.c[0].core->connected()); // who is already in stays
        CHECK(slurp(ban_file).find("127.0.0.1\n") != std::string::npos);
        const ServerStats& st = r.finish();
        CHECK(st.kicks == 2 && st.refused_banned > 0);
    }
    { // the next run reads the file
        Rig r(5000, [&](ServerConfig& c) { c.ban_file = ban_file; });
        r.hold({0, 0, 0}, {10, 0, 0}, {}, 600);
        CHECK(!r.c[0].core->connected() && !r.c[1].core->connected());
        r.server->command("unban 127.0.0.1");
        r.hold({0, 0, 0}, {10, 0, 0}, {}, 700);
        CHECK(r.c[0].core->connected() && r.c[1].core->connected() && slurp(ban_file).find("127.0.0.1") == std::string::npos);
    }
}

// The saved world: where a player was, and the world's variables (set by the host or at
// the console, told to everyone), are there again after the server restarts.
static void test_world() {
    const std::string file = temp_dir() + "/world";
    {
        Rig r(5000, [&](ServerConfig& c) { c.world_file = file; });
        r.hold({12, 34, 5}, {50, 0, 0}, {}, 400);
        CHECK(r.c[0].core->connected() && r.c[1].core->connected() && !r.c[0].core->has_spawn());
        const int lo = r.c[0].core->id() < r.c[1].core->id() ? 0 : 1, hi = 1 - lo;
        CHECK(r.c[lo].core->host() && !r.c[hi].core->host());
        r.c[hi].core->set_var("time", "01:00:00"); // not the host: not heard
        r.c[lo].core->set_var("weather", "abc");
        r.server->command("set mode co op");
        r.hold({12, 34, 5}, {50, 0, 0}, {}, 400);
        for (int i = 0; i < 2; ++i) {
            const auto& v = r.c[i].core->vars();
            CHECK(v.count("weather") && v.at("weather") == "abc" && v.count("mode") && v.at("mode") == "co op" && !v.count("time"));
        }
        r.server->command("save");
        for (int t = 0; t < 50 && r.logged("saved to") < 1; ++t) r.hold({12, 34, 5}, {50, 0, 0}, {}, 100); // a busy disk takes its time
        CHECK(r.logged("saved to") == 1);
        std::string text = slurp(file);
        CHECK(text.find("mpworld 3\n") == 0 && text.find("player r0 12.000 34.000 5.000 ") != std::string::npos && text.find("var weather abc\n") != std::string::npos);
        r.hold({-7, 8, 9}, {50, 0, 0}, {}, 200); // it moves on: the place saved when the server stops is the last one
        CHECK(r.finish().saves >= 2);
    }
    {
        Rig r(5000, [&](ServerConfig& c) { c.world_file = file; });
        r.hold({0, 0, 0}, {50, 0, 0}, {}, 400);
        CHECK(r.c[0].core->connected() && r.c[0].core->has_spawn() && (r.c[0].core->spawn_pos() - Vec3{-7, 8, 9}).length() < 0.01f);
        CHECK(r.c[1].core->has_spawn() && (r.c[1].core->spawn_pos() - Vec3{50, 0, 0}).length() < 0.01f);
        const auto& v = r.c[1].core->vars(); // told on joining
        CHECK(v.count("weather") && v.at("weather") == "abc" && v.count("mode") && v.at("mode") == "co op");
    }
    // A file that is something else is refused, and left as it is.
    const std::string other = temp_dir() + "/notes.txt";
    { std::ofstream f(other); f << "my notes\n"; }
    ServerConfig sc;
    sc.bind = "127.0.0.1"; sc.port = 0; sc.world_file = other;
    Server server(sc);
    CHECK(!server.start() && !server.error().empty() && slurp(other) == "my notes\n");
    // The file's own escaping, for scripts' data.
    World w, back;
    w.store["a key"] = "line1\nline2 \\ \x01 end"; // a newline, a backslash, a control byte
    w.vars["k"] = "v v";
    auto kept = [](Vec3 pos, float heading, int health, double seconds, uint64_t seen, const std::string& owner) {
        SavedPlayer p;
        p.pos = pos; p.heading = heading; p.health = health; p.seconds = seconds; p.last_seen = seen; p.owner = owner;
        return p;
    };
    w.players["p"] = kept({1, 2, 3}, 0.5f, 80, 12.5, 99, std::string(64, 'c'));
    w.players["q"] = kept({4, 5, 6}, 0, 100, 1, 7, {});
    const std::string wf = temp_dir() + "/w2";
    CHECK(w.save(wf) && back.load(wf) == World::Load::Ok && back.store == w.store && back.vars == w.vars && back.players.count("p") && back.players["p"].health == 80 && back.players["p"].last_seen == 99);
    CHECK(back.players["p"].owner == std::string(64, 'c') && back.players.count("q") && back.players["q"].owner.empty());
}

// A name's saved place belongs to the key that first used it: the same name without that
// key, or with another, is not let in; the key itself comes back to where it left.
// Clients of a server of our own, on any socket: pumped together, each sending a state while connected.
struct Pool {
    struct G { UdpSocket sock; std::unique_ptr<ClientCore> core; Addr to; };
    std::vector<std::unique_ptr<G>> g;
    G& add(const std::string& bind, const Addr& to, const std::string& name, const std::string& identity = "") {
        auto x = std::make_unique<G>();
        CHECK(x->sock.open(bind, 0));
        ClientConfig cc;
        cc.name = name; cc.identity = identity;
        UdpSocket* s = &x->sock;
        x->to = to;
        x->core = std::make_unique<ClientCore>(cc, 4000 + g.size() * 17 + (now_us() & 0xFFF), [s, to](const uint8_t* d, size_t n) { s->send(d, n, to); });
        g.push_back(std::move(x));
        return *g.back();
    }
    void pump(int ms) {
        uint8_t b[2048];
        Addr from;
        const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            for (auto& x : g) {
                const uint64_t now = now_us();
                x->core->update(now);
                if (x->core->connected()) x->core->send_state(now, {1, 2, 3}, {}, 0, 0);
                for (int n; (n = x->sock.recv(b, sizeof b, from)) >= 0;) x->core->on_packet(b, static_cast<size_t>(n), now);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    int connected() const { int n = 0; for (auto& x : g) n += x->core->connected(); return n; }
};

// Joining over and over from one address is held back (every join and leave is told to
// everyone here), and one address holds only so many places; those already here stay.
static void test_join_churn() {
    ServerConfig sc;
    sc.bind = "127.0.0.1"; sc.port = 0; sc.max_players = 8; sc.limit_loopback = true; sc.join_burst = 2; sc.max_per_ip = 3;
    Server server(sc);
    CHECK(server.start());
    std::atomic<bool> stop{false};
    std::thread th([&] { server.run(stop); });
    Addr sa;
    parse_addr("127.0.0.1", server.port(), sa);
    Pool p;
    for (int i = 0; i < 5; ++i) p.add("127.0.0.1", sa, "j" + std::to_string(i));
    p.pump(400);
    CHECK(p.connected() == 2); // two at once...
    p.pump(1300);
    CHECK(p.connected() == 3); // ...then one a second, and three from one address at most
    p.pump(1200);
    int rejected = 0;
    for (auto& x : p.g) rejected += x->core->rejected();
    CHECK(p.connected() == 3 && rejected >= 1);
    stop = true;
    th.join();
    CHECK(server.stats().join_limited > 0 && server.stats().peak_players == 3 && server.stats().kicks == 0);
}

// A name is added to the saved world only once it has been played a while.
static void test_saved_records() {
    const std::string wf = temp_dir() + "/w-rec";
    std::remove(wf.c_str());
    Rig r(5000, [&](ServerConfig& sc) { sc.world_file = wf; sc.remember_after_s = 1; });
    r.hold({1, 2, 3}, {4, 5, 6}, {}, 300);
    r.c[0].core->disconnect(); // here 0.3 s: not kept
    const uint64_t until = now_us() + 1'000'000;
    while (now_us() < until) { r.io(1); r.c[1].core->send_state(now_us(), {4, 5, 6}, {}, 0, 0); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    r.finish(); // (saves on the way out: r1 has played 1.3 s)
    World w;
    CHECK(w.load(wf) == World::Load::Ok && !w.players.count("r0") && w.players.count("r1"));
}

// A name in use is its player's: another address without its key is turned away, the same
// address (its game back after a crash) takes over. A key does not claim a name kept without one.
static void test_live_names() {
    UdpSocket probe;
    if (!probe.open("::1", 0)) { std::printf("note: no IPv6 loopback, the live name test is skipped\n"); return; }
    const std::string wf = temp_dir() + "/w-names";
    std::remove(wf.c_str());
    ServerConfig sc;
    sc.port = 0; sc.max_players = 6; sc.remember_after_s = 0; sc.world_file = wf;
    Server server(sc);
    CHECK(server.start());
    std::atomic<bool> stop{false};
    std::thread th([&] { server.run(stop); });
    Addr a4, a6;
    CHECK(parse_endpoint("127.0.0.1:" + std::to_string(server.port()), a4) && parse_endpoint("[::1]:" + std::to_string(server.port()), a6));
    Pool p;
    auto& a = p.add("127.0.0.1", a4, "dup");
    p.pump(300);
    CHECK(a.core->connected());
    auto& b = p.add("::", a6, "dup"); // another address, no key
    p.pump(400);
    CHECK(b.core->rejected() && a.core->connected());
    auto& c = p.add("127.0.0.1", a4, "dup"); // the same address, another port: its game back
    p.pump(400);
    CHECK(c.core->connected() && !a.core->connected());
    auto& d = p.add("127.0.0.1", a4, "free");
    p.pump(300);
    CHECK(d.core->connected());
    d.core->disconnect();
    p.pump(100);
    auto& e = p.add("::", a6, "free", std::string(64, 'a')); // a key, on a name kept without one
    p.pump(300);
    CHECK(e.core->connected());
    e.core->disconnect();
    p.pump(100);
    auto& f = p.add("127.0.0.1", a4, "free"); // still anyone's
    p.pump(300);
    CHECK(f.core->connected());
    stop = true;
    th.join();
    World w;
    CHECK(w.load(wf) == World::Load::Ok && w.players.count("free") && w.players["free"].owner.empty());
}

// A thrown thing flies no faster than anything flies: it cannot hop onto a player and blow up there.
static void test_projectile_hop() {
    Rig r;
    Vec3 pos[2] = {{0, 0, 0}, {100, 0, 0}};
    int damage = 0;
    r.c[1].core->set_damage_hook([&](uint8_t, int amount) { damage += amount; });
    auto run = [&](int ms) {
        const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            for (int i = 0; i < 2; ++i) { r.io(i); r.c[i].core->send_state(now_us(), pos[i], {}, 0, 0); }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    run(500);
    ClientCore& me = *r.c[0].core;
    me.send_projectile(1, ShotKind::Flying, 0, 0x77, {1, 0, 0}, {});
    run(50);
    me.send_projectile(1, ShotKind::Flying, 0, 0x77, {99, 0, 0}, {}); // 98 m in 50 ms
    run(50);
    me.send_projectile(1, ShotKind::Exploded, 0, 0x77, {99, 0, 0}, {});
    run(300);
    CHECK(damage == 0 && r.c[1].core->health() == 100);
    const ServerStats& st = r.finish();
    CHECK(st.violations >= 1 && st.blasts == 0);
}

// Being away a moment buys no jump: once every 2 s, back from a loading screen or not.
static void test_away_jump() {
    Rig r;
    auto run = [&](Vec3 p0, uint8_t f0, int ms) {
        const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            r.io(0); r.io(1);
            r.c[0].core->send_state(now_us(), p0, {}, 0, f0);
            r.c[1].core->send_state(now_us(), {10, 0, 0}, {}, 0, 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    run({0, 0, 0}, 0, 300);
    run({500, 0, 0}, 0, 200); // a jump: allowed
    CHECK(r.seen0() && std::fabs(r.seen0()->sample.pos.x - 500.0f) < 0.1f);
    run({500, 0, 0}, kFlagAway, 700);
    run({1000, 0, 0}, 0, 300); // back, and somewhere else again at once: refused
    CHECK(r.seen0() && std::fabs(r.seen0()->sample.pos.x - 500.0f) < 0.1f);
    run({1000, 0, 0}, 0, 1200); // 2 s after the last jump: allowed
    CHECK(r.seen0() && std::fabs(r.seen0()->sample.pos.x - 1000.0f) < 0.1f);
    CHECK(r.finish().violations > 0);
}

// A recorded Connect played back from the address it came from, after the session moved on,
// makes no second player under that name.
static void test_connect_replay() {
    Rig r;
    std::vector<uint8_t> connect;
    r.tap = [&](const uint8_t* d, size_t n) { if (n > 60 && d[3] == static_cast<uint8_t>(Msg::Connect)) connect.assign(d, d + n); };
    r.hold({0, 0, 0}, {10, 0, 0}, {}, 400);
    r.tap = nullptr;
    CHECK(r.seen0() != nullptr && !connect.empty());
    const uint16_t before = r.c[0].sock.port();
    CHECK(r.c[0].sock.open("127.0.0.1", 0) && r.c[0].sock.port() != before);
    r.hold({5, 0, 0}, {10, 0, 0}, {}, 400); // the session follows it to its new address
    UdpSocket old;
    CHECK(old.open("127.0.0.1", before));
    for (int i = 0; i < 3; ++i) { old.send(connect.data(), connect.size(), r.sa); r.hold({5, 0, 0}, {10, 0, 0}, {}, 100); }
    r.hold({5, 0, 0}, {10, 0, 0}, {}, 200);
    CHECK(r.c[0].core->connected() && r.c[1].core->connected());
    const ServerStats& st = r.finish();
    CHECK(st.replayed >= 1 && st.peak_players == 2 && st.migrations == 1);
}

static void test_identity() {
    uint8_t seed[32] = {7}, pub[32], sig[64];
    const uint8_t text[5] = {1, 2, 3, 4, 5};
    id_public(pub, seed);
    id_sign(sig, seed, text, sizeof text);
    CHECK(id_check(sig, pub, text, sizeof text));
    sig[3] ^= 1;
    CHECK(!id_check(sig, pub, text, sizeof text));

    const std::string wf = temp_dir() + "/w-id";
    std::remove(wf.c_str());
    Rig r(5000, [&](ServerConfig& sc) { sc.world_file = wf; });
    const std::string key_a(64, 'a'), key_b = "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    auto join = [&](int i, const std::string& identity) {
        ClientConfig cc;
        cc.name = "keeper"; cc.identity = identity;
        UdpSocket* s = &r.c[i].sock;
        Addr a = r.sa;
        r.c[i].core = std::make_unique<ClientCore>(cc, 7000 + static_cast<uint64_t>(now_us() & 0xFFFF), [s, a](const uint8_t* d, size_t n) { s->send(d, n, a); });
        uint64_t until = now_us() + 600'000;
        while (now_us() < until && !r.c[i].core->connected() && !r.c[i].core->rejected()) {
            r.io(i);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return r.c[i].core->connected();
    };
    CHECK(join(0, key_a));
    for (int n = 0; n < 40; ++n) { r.io(0); r.c[0].core->send_state(now_us(), {30, 40, 5}, {}, 0, 0); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
    r.c[0].core->disconnect();
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    CHECK(!join(1, "") && r.c[1].core->rejected());    // the name alone is not enough
    CHECK(!join(1, key_b) && r.c[1].core->rejected()); // nor is another key
    CHECK(join(0, key_a));
    const ServerStats& st = r.finish();
    CHECK(st.name_taken == 2);
    World back;
    CHECK(back.load(wf) == World::Load::Ok && back.players.count("keeper") && back.players["keeper"].owner.size() == 64);
}

// Lua scripts: events in, the server's functions out; a script cannot reach the file
// system, and one that never returns is stopped without taking the server down.
// A server played by hand: a real handshake, then whatever sealed message a test wants the
// client to hear, valid or not. What the client sends is kept, and can be opened.
struct FakeServer {
    std::vector<std::vector<uint8_t>> sent;
    std::unique_ptr<ClientCore> core;
    Session sv;
    uint8_t sec[32] = {}, pub[32] = {};
    uint64_t now = 1'000'000;
    std::string password;
    explicit FakeServer(ClientConfig cc = {}) : password(cc.password) {
        if (cc.name.empty()) cc.name = "fz";
        core = std::make_unique<ClientCore>(cc, 5, [this](const uint8_t* d, size_t n) { sent.emplace_back(d, d + n); });
        random_bytes(sec, 32);
        x25519_public(pub, sec);
    }
    // Hello, Challenge, Connect, then `w` sealed (false: the client stopped before its Connect).
    bool join(WelcomeMsg w = {}) {
        core->update(now);
        ChallengeMsg ch;
        ch.nonce = 5; ch.cookie = 9;
        std::memcpy(ch.server_pub, pub, 32);
        uint8_t b[256];
        sent.clear();
        core->on_packet(b, encode(ch, b, sizeof b), now);
        const std::vector<uint8_t>* connect = nullptr;
        for (const auto& p : sent) if (p.size() > kConnectPrefix && p[3] == static_cast<uint8_t>(Msg::Connect)) connect = &p;
        if (!connect) return false;
        if (!derive_key(sv.key, sec, connect->data() + 20, connect->data() + 20, pub, password)) return false;
        if (!w.token) { w.id = 3; w.token = 77; w.tick_rate = 60; w.server_time = now; w.max_street = 40; }
        deliver(b, encode(w, b, sizeof b));
        return core->connected();
    }
    void deliver(const uint8_t* plain, size_t n) {
        uint8_t out[kMaxDatagram + 64];
        if (size_t k = seal(sv, true, plain, n, kPrefix, out, sizeof out)) core->on_packet(out, k, now);
    }
    void reliable(uint16_t id, RelKind kind, uint16_t player, std::string_view name, uint16_t other, uint8_t value, std::string_view text, uint8_t damage = 0) {
        uint8_t b[512];
        deliver(b, encode_reliable(id, kind, player, name, other, value, text, damage, 0, 0, b, sizeof b));
    }
    // The client's Mission messages sent since the last call, opened.
    std::vector<MissionMsg> missions_sent() {
        std::vector<MissionMsg> out;
        for (const auto& p : sent) {
            uint8_t plain[kMaxDatagram + 64];
            size_t n = open(sv, false, p.data(), p.size(), kClientPrefix, plain, sizeof plain);
            if (!n) continue;
            Reader r(plain, n);
            Msg t;
            if (!parse_header(r, t) || t != Msg::Mission) continue;
            r.u16();
            MissionMsg m;
            if (decode(m, r)) out.push_back(m);
        }
        sent.clear();
        return out;
    }
};

static bool printable_text(const std::string& s) {
    return std::none_of(s.begin(), s.end(), [](char c) { return static_cast<unsigned char>(c) < 32 || c == 127; });
}

// A hostile server: sealed noise of every kind, and well-formed messages with bad strings and
// places, must not crash the client nor reach the game.
static void test_sealed_fuzz() {
    { // the spawn the server names must be a place in the world
        FakeServer f;
        WelcomeMsg w; w.id = 3; w.token = 77; w.has_spawn = true; w.spawn = {1e30f, 0, 0};
        CHECK(f.join(w) && !f.core->has_spawn());
        FakeServer g;
        w.spawn = {1, 2, 3};
        CHECK(g.join(w) && g.core->has_spawn() && (g.core->spawn_pos() - Vec3{1, 2, 3}).length() < 1e-4f);
    }
    { // pinned to another key: no Connect goes out
        uint8_t other_sec[32], other_pub[32];
        random_bytes(other_sec, 32); x25519_public(other_pub, other_sec);
        ClientConfig cc; cc.server_key = to_hex(other_pub, 32);
        FakeServer f(cc);
        CHECK(!f.join() && f.core->wrong_server_key() && !f.core->connected());
    }
    FakeServer f;
    CHECK(f.join());
    int texts = 0, bad = 0;
    f.core->set_text_hook([&](const std::string& t) { texts++; if (t.empty() || !printable_text(t)) bad++; });
    f.core->set_mission_hook([&](const MissionView& m) { if (!printable_text(m.name) || !printable_text(m.goal)) bad++; });
    std::mt19937_64 rng(7);
    const Msg kinds[] = {Msg::Snapshot, Msg::Reliable, Msg::Shots, Msg::Welcome, Msg::Reject, Msg::Disconnect, Msg::Chat, Msg::Mission};
    uint8_t b[600];
    for (int i = 0; i < 60000; ++i) {
        f.now += 1000;
        if (i % 3 == 0) { // well formed, with any bytes for its strings
            std::string name(rng() % 24, ' '), text(rng() % 130, ' ');
            for (char& c : name) c = static_cast<char>(rng());
            for (char& c : text) c = static_cast<char>(rng());
            const auto kind = static_cast<RelKind>(1 + rng() % 9);
            f.reliable(static_cast<uint16_t>(rng() % 40), kind, static_cast<uint16_t>(rng() % 70), name, static_cast<uint16_t>(rng() % 300),
                       static_cast<uint8_t>(rng() % 5), text, static_cast<uint8_t>(rng() % 4));
        } else {
            Writer w(b, sizeof b);
            begin(w, kinds[rng() % std::size(kinds)]);
            for (size_t k = rng() % 500; k; --k) w.u8(static_cast<uint8_t>(rng()));
            f.deliver(b, w.size());
        }
        f.core->update(f.now);
        if (f.core->closed()) break; // a Disconnect that happened to carry the token
    }
    CHECK(bad == 0);
    for (uint16_t id : f.core->live()) CHECK(f.core->replicas()[id].name.empty() || valid_name(f.core->replicas()[id].name));
    for (const auto& [k, m] : f.core->marks()) CHECK(printable_text(m.label) && world_pos(m.pos) && std::isfinite(m.radius));
    // The sealed decoders on their own, on the same kind of noise.
    for (int i = 0; i < 200000; ++i) {
        size_t n = rng() % 300;
        for (size_t k = 0; k < n; ++k) b[k] = static_cast<uint8_t>(rng());
        Reader r1(b, n), r2(b, n), r3(b, n), r4(b, n), r5(b, n), r6(b, n), r7(b, n);
        ReliableMsg rm; SnapshotHeader sh; WelcomeMsg wm; MissionMsg mm; SetVarMsg vm; HarmMsg hm; UseMsg um;
        decode(rm, r1); decode(sh, r2); decode(wm, r3); decode(mm, r4); decode(vm, r5); decode(hm, r6); decode(um, r7);
    }
}

// Reliable ids wrap at 65535 within a lane; one that comes early across the wrap waits for the one before.
static void test_reliable_lane_wrap() {
    FakeServer f;
    CHECK(f.join());
    std::vector<int> order;
    f.core->set_text_hook([&](const std::string& t) { order.push_back(std::atoi(t.c_str())); });
    const int total = 70000;
    for (int i = 1; i <= total; ++i) {
        if (i == 65535) { // 0 (the 65536th) comes before 65535
            f.reliable(0, RelKind::Text, 0, {}, 0, 0, std::to_string(65536));
            f.reliable(65535, RelKind::Text, 0, {}, 0, 0, std::to_string(65535));
            ++i;
            continue;
        }
        f.reliable(static_cast<uint16_t>(i), RelKind::Text, 0, {}, 0, 0, std::to_string(i));
    }
    bool in_order = static_cast<int>(order.size()) == total;
    for (int i = 0; in_order && i < total; ++i) in_order = order[static_cast<size_t>(i)] == i + 1;
    CHECK(in_order);
}

// The end of our mission is said until the server has it, not three times and never again.
static void test_mission_end_lost() {
    FakeServer f;
    CHECK(f.join());
    const uint16_t me = f.core->id();
    const uint8_t running = static_cast<uint8_t>(MissionSt::Running), passed = static_cast<uint8_t>(MissionSt::Passed);
    f.core->report_mission(MissionSt::Running, 0, false, "heist", "");
    f.reliable(1, RelKind::Mission, me, "heist", 1, running, "");
    for (int i = 0; i < 20; ++i) { f.now += 50'000; f.core->update(f.now); }
    f.missions_sent();
    f.core->report_mission(MissionSt::Passed, 0, false, "heist", ""); // and every copy of it is lost
    int ends = 0;
    for (int i = 0; i < 120; ++i) { f.now += 50'000; f.core->update(f.now); for (const auto& m : f.missions_sent()) ends += (m.state & 7) == passed; }
    CHECK(ends >= 7); // three at once, then once a second
    f.reliable(2, RelKind::Mission, me, "heist", 1, passed, ""); // heard at last
    int after = 0;
    for (int i = 0; i < 60; ++i) { f.now += 50'000; f.core->update(f.now); for (const auto& m : f.missions_sent()) after += (m.state & 7) == passed; }
    CHECK(after == 0);
}

// A mark's place reads the same whatever the process's numeric locale (a decimal comma).
static void test_mark_locale() {
    FakeServer f;
    CHECK(f.join());
    const char* was = std::setlocale(LC_NUMERIC, nullptr);
    std::string saved = was ? was : "C";
    const bool comma = std::setlocale(LC_NUMERIC, "ru_RU.utf8") || std::setlocale(LC_NUMERIC, "de_DE.UTF-8");
    f.reliable(1, RelKind::Mark, 4, "here", 0, static_cast<uint8_t>(MarkKind::Point), "1.50 -2.25 3.00 4.0");
    std::setlocale(LC_NUMERIC, saved.c_str());
    auto it = f.core->marks().find(4);
    CHECK(it != f.core->marks().end() && (it->second.pos - Vec3{1.5f, -2.25f, 3.0f}).length() < 1e-4f && std::fabs(it->second.radius - 4.0f) < 1e-4f);
    if (!comma) std::printf("(no comma locale here: the mark test ran in C)\n");
}

// Scripts: an event set off from inside a handler does not restart the count; time spent
// inside one library call, and memory, are bounded too.
static void test_script_limits() {
    const char* code = R"lua(
        on("mission", function() end)
        on("command", function(name, rest)
            if name == "nest" then while true do mission_start("a") mission_end(true) end end
            if name == "upper" then local s = ("x"):rep(30000000) while true do s = s:upper():lower() end end
            if name == "hog" then local t = {} for i = 1, 1e9 do t[i] = ("y"):rep(1000000) .. i end end
            if name == "alive" then log("still here"); return true end
        end)
    )lua";
    Rig r(5000, [&](ServerConfig& c) { c.script_text = code; });
    r.hold({10, 10, 0}, {20, 10, 0}, {}, 400);
    CHECK(r.c[0].core->connected() && r.c[1].core->connected());
    const uint64_t t0 = now_us();
    r.server->command("nest");
    r.server->command("upper");
    r.server->command("hog");
    r.server->command("alive");
    r.hold({10, 10, 0}, {20, 10, 0}, {}, 1500);
    CHECK(r.logged("still here") == 1 && r.logged("script error in 'command'") == 3);
    CHECK(now_us() - t0 < 5'000'000); // (the clients may be gone: "nest" floods them with mission news, which is the server's to shed)
}

static void test_script() {
    const char* code = R"lua(
        assert(io == nil and os == nil and load == nil and dofile == nil and require == nil and debug == nil)
        on("start", function() log("script started") end)
        on("join", function(id)
            say("welcome " .. player(id).name)
            save("joins", (tonumber(saved("joins")) or 0) + 1)
            set_var("mode", "dm")
        end)
        on("leave", function(id, name) log("bye " .. name) end)
        on("hit", function(s, v, hp) log("hit " .. s .. ">" .. v .. " hp " .. hp) end)
        on("death", function(v, k) if k then tell(k, "you got " .. player(v).name) end end)
        on("respawn", function(id) log("back " .. id) end)
        on("var", function(id, k, v) if k == "host.locked" then return false end end)
        on("command", function(name, rest)
            if name == "boot" then kick(tonumber(rest)); return true end
            if name == "spin" then while true do end end
            if name == "spin2" then while true do pcall(function() while true do end end) end end
            if name == "bomb" then string.find(("a"):rep(5000), ".-.-.-.-.-.-.-.-.-b") end
            if name == "count" then log("players " .. #players() .. " joins " .. saved("joins") .. " mode " .. get_var("mode")); return true end
            if name == "oops" then error("boom") end
            if name == "heal" then set_health(tonumber(rest), 77); return true end
        end)
    )lua";
    const std::string file = temp_dir() + "/script-world";
    {
        Rig r(5000, [&](ServerConfig& c) { c.script_text = code; c.hit_damage = 100; c.respawn_ms = 300; c.world_file = file; });
        std::vector<std::string> texts[2];
        for (int i = 0; i < 2; ++i) r.c[i].core->set_text_hook([&texts, i](const std::string& t) { texts[i].push_back(t); });
        r.hold({10, 10, 0}, {20, 10, 0}, {}, 400);
        CHECK(r.c[0].core->connected() && r.c[1].core->connected() && r.logged("script started") == 1);
        const uint16_t id0 = r.c[0].core->id(), id1 = r.c[1].core->id();
        CHECK(std::count(texts[0].begin(), texts[0].end(), "welcome r0") == 1 && std::count(texts[1].begin(), texts[1].end(), "welcome r1") == 1);
        CHECK(r.c[0].core->vars().count("mode") && r.c[1].core->vars().at("mode") == "dm");
        r.c[0].core->send_fire(now_us(), {10, 10, 0}, {1, 0, 0});
        r.hold({10, 10, 0}, {20, 10, 0}, {}, 200);
        CHECK(r.logged("hit " + std::to_string(id0) + ">" + std::to_string(id1) + " hp 0") == 1 && std::count(texts[0].begin(), texts[0].end(), "you got r1") == 1);
        r.hold({10, 10, 0}, {20, 10, 0}, {}, 400);
        CHECK(r.logged("back " + std::to_string(id1)) == 1);
        const int lo = id0 < id1 ? 0 : 1;
        r.c[lo].core->set_var("host.locked", "1"); // the script says no
        r.c[lo].core->set_var("host.open", "1");
        r.server->command("count");
        r.server->command("oops");
        r.server->command("heal " + std::to_string(id1));
        r.hold({10, 10, 0}, {20, 10, 0}, {}, 400);
        CHECK(!r.c[1].core->vars().count("host.locked") && r.c[1].core->vars().count("host.open"));
        CHECK(r.logged("players 2 joins 2 mode dm") == 1 && r.logged("boom") == 1 && r.logged("unknown command 'oops'") == 1);
        CHECK(r.c[1].core->health() >= 77 && r.c[1].core->health() <= 79); // set to 77, and it may have mended a little since
        r.server->command("spin"); // never returns: stopped, and the server carries on
        r.server->command("count");
        r.hold({10, 10, 0}, {20, 10, 0}, {}, 1500);
        CHECK(r.logged("ran too long") == 1 && r.logged("players 2 joins 2") == 2 && r.c[0].core->connected() && r.c[1].core->connected());
        r.server->command("spin2"); // catches the error and loops on: stopped all the same
        r.server->command("bomb");  // a pattern that would match for hours inside one library call
        r.server->command("kick 4294967295"); // not a slot
        r.server->command("count");
        r.hold({10, 10, 0}, {20, 10, 0}, {}, 3000);
        CHECK(r.logged("ran too long") == 2 && r.logged("took too long") == 1 && r.logged("players 2 joins 2") == 3 && r.c[0].core->connected() && r.c[1].core->connected());
        r.server->command("boot " + std::to_string(id1));
        r.hold({10, 10, 0}, {20, 10, 0}, {}, 300);
        CHECK(r.c[1].core->closed() && r.c[1].core->bye() == Bye::Kicked && r.logged("bye r1") == 1);
        r.finish();
        CHECK(slurp(file).find("store joins 2\n") != std::string::npos && slurp(file).find("var mode dm\n") != std::string::npos);
    }
    ServerConfig sc;
    sc.bind = "127.0.0.1"; sc.port = 0; sc.script_text = "this is not lua";
    Server bad(sc);
    CHECK(!bad.start() && bad.error().find("script") == 0);
    sc.script_text = "error('no good')";
    Server bad2(sc);
    CHECK(!bad2.start() && bad2.error().find("no good") != std::string::npos);
}

// Protocol 11: a street car another player drives off in is handed over under its id (and
// the game that listed it is told), the host sets only its own variables, harm to one ped is
// told to its owner once per tick, and a car says its steering, and whether it burns or is wrecked.
static void test_carjack_host_vars_harm() {
    Detail d;
    d.known = kCarEngine | kCarWrecked | kCarBurning | kCarSteer; d.on = kCarWrecked | kCarBurning; d.steer = -35;
    uint8_t b[64];
    { Writer w(b, sizeof b); put_detail(w, d); CHECK(w.size() == detail_size(d)); Reader rd(b, w.size()); Detail back; CHECK(get_detail(rd, back) && back == d); }
    for (int bad = 0; bad < 3; ++bad) {
        Detail x = d;
        if (bad == 0) x.steer = -100;                       // no wheel turns that far
        if (bad == 1) { x.known = kCarEngine; x.on = kCarWrecked; } // a switch it did not say it can read
        if (bad == 2) x.on |= kCarDoors;                    // doors are told in `open`
        Writer w(b, sizeof b); put_detail(w, x); Reader rd(b, w.size()); Detail back;
        CHECK(!get_detail(rd, back));
    }
    CHECK(car_part(Detail{.steer = 3}) && !ped_part(Detail{.steer = 3}));

    Rig r;
    Vec3 pos[2] = {{0, 0, 0}, {12, 0, 0}};
    Meta meta[2];
    uint8_t flags[2]{};
    OwnedEntity list[2][4];
    int count[2] = {0, 0};
    struct Given { int k; uint8_t gen; uint16_t id, holder; };
    std::vector<Given> given[2];
    struct Hurt { int k, amount; };
    std::vector<Hurt> hurt[2];
    std::vector<std::pair<std::string, std::string>> vars[2];
    for (int i = 0; i < 2; ++i) {
        r.c[i].core->set_given_hook([&given, i](int k, uint8_t gen, uint16_t id, uint16_t holder) { given[i].push_back({k, gen, id, holder}); });
        r.c[i].core->set_harm_hook([&hurt, i](int k, uint8_t, uint16_t, int amount, int) { hurt[i].push_back({k, amount}); });
        r.c[i].core->set_var_hook([&vars, i](const std::string& k, const std::string& v) { vars[i].push_back({k, v}); });
    }
    uint64_t next_entities = 0;
    auto run = [&](int ms) {
        const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            const uint64_t now = now_us();
            const bool share = now >= next_entities;
            if (share) next_entities = now + 100'000;
            for (int i = 0; i < 2; ++i) {
                r.io(i);
                r.c[i].core->send_state(now, pos[i], {}, 0, flags[i], meta[i]);
                if (share) r.c[i].core->send_entities(now, list[i], count[i]);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    run(450);
    CHECK(r.c[0].core->connected() && r.c[1].core->connected());
    const int lo = r.c[0].core->id() < r.c[1].core->id() ? 0 : 1, hi = 1 - lo;
    const uint16_t lo_id = r.c[lo].core->id(), hi_id = r.c[hi].core->id();
    CHECK(r.c[lo].core->authority() && r.c[lo].core->host());
    pos[lo] = {0, 0, 0}; pos[hi] = {12, 0, 0};
    // The authority's street: a pedestrian by the other player, a car beside it, a car beside itself.
    auto put = [&](int k, Kind kind, uint64_t model, Vec3 at) {
        OwnedEntity& e = list[lo][k];
        e = {}; e.k = static_cast<uint8_t>(k); e.kind = kind; e.model = model; e.pos = at;
        if (kind == Kind::Vehicle) { e.model2 = 0x77; e.has_detail = true; e.detail.known = kCarEngine | kCarSteer; e.detail.on = kCarEngine; e.detail.steer = 12; }
    };
    put(0, Kind::Ped, 0x1000, {11, 0, 0});
    put(1, Kind::Vehicle, 0x5000, {14, 0, 0});
    put(2, Kind::Vehicle, 0x6000, {2, 0, 0});
    count[lo] = 3;
    run(400);
    const uint16_t street_car = sid_of(*r.c[hi].core, entity_id(lo_id, 1)), own_car = sid_of(*r.c[hi].core, entity_id(lo_id, 2));
    CHECK(is_entity(street_car) && is_entity(own_car) && r.seen(hi, entity_id(lo_id, 1)) && r.seen(hi, entity_id(lo_id, 1))->detail.steer == 12);

    // --- the host's variables: its clock, its weather, its jump, and "host." names; nothing else ---
    r.c[lo].core->set_var("mode", "mine");        // a script's or the admin's
    r.c[lo].core->set_var("time", "25:00");       // no such hour
    r.c[lo].core->set_var("ev.warp", "1 2 3 1 " + std::to_string(hi_id) + " 0"); // a jump in another player's name
    r.c[lo].core->set_var("host.color", "red");
    r.c[lo].core->set_var("time", "07:30:00");
    run(400);
    auto had = [&](int who, const char* k) { return std::count_if(vars[who].begin(), vars[who].end(), [&](const auto& kv) { return kv.first == k; }); };
    CHECK(had(hi, "mode") == 0 && had(hi, "ev.warp") == 0 && had(hi, "host.color") == 1 && r.c[hi].core->vars().count("time") && r.c[hi].core->vars().at("time") == "07:30:00");

    // --- harm: two reports at once, one message to the owner ---
    for (int round = 0; round < 3; ++round) {
        r.c[hi].core->harm(sid_of(*r.c[hi].core, entity_id(lo_id, 0)), 4, false, Cause::Melee);
        r.c[hi].core->update(now_us()); // sent now: two reports a moment apart, in one tick of the server
        r.c[hi].core->harm(sid_of(*r.c[hi].core, entity_id(lo_id, 0)), 6, false, Cause::Melee);
        r.c[hi].core->update(now_us());
        run(250);
    }
    int sum = 0;
    for (const Hurt& h : hurt[lo]) { CHECK(h.k == 0); sum += h.amount; }
    CHECK(sum == 30 && hurt[lo].size() < 6);

    // --- carjack: the other player gets into the street car it is shown ---
    flags[hi] = kFlagVehicle; meta[hi].model = 0xBB; meta[hi].model2 = 0x5000; meta[hi].car = street_car;
    run(400);
    CHECK(r.c[hi].core->my_car() == street_car && r.seen(lo, hi_id) && r.seen(lo, hi_id)->meta.car == street_car);
    CHECK(given[lo].size() == 1 && given[lo][0].k == 1 && given[lo][0].id == street_car && given[lo][0].holder == hi_id && given[hi].empty());
    // Its old owner goes on listing it (as a game that has not let it go yet would): not heard again, so not two cars.
    run(600);
    CHECK(!r.seen(hi, entity_id(lo_id, 1)) && !r.seen(hi, street_car));
    // A late packet of the old owner (sampled before the car changed hands) does not count, even under a new generation.
    list[lo][1].gen = 1; list[lo][1].model = 0x5001;
    {
        const uint64_t old = now_us() - 1'400'000;
        next_entities = now_us() + 10'000'000; // nothing newer meanwhile
        for (int i = 0; i < 20; ++i) { r.c[lo].core->send_entities(old + static_cast<uint64_t>(i), list[lo], count[lo]); run(5); }
        run(100);
        CHECK(!r.seen(hi, entity_id(lo_id, 1)));
        next_entities = 0;
    }
    // The index used for something else is heard again.
    run(400);
    CHECK(r.seen(hi, entity_id(lo_id, 1)) && sid_of(*r.c[hi].core, entity_id(lo_id, 1)) != street_car);

    // --- the authority gets into a car of its own street: it keeps the id the other player knows ---
    flags[lo] = kFlagVehicle; meta[lo].model = 0xAA; meta[lo].model2 = 0x6000; meta[lo].car = kNoLink;
    run(400);
    CHECK(r.c[lo].core->my_car() == own_car && r.seen(hi, lo_id) && r.seen(hi, lo_id)->meta.car == own_car && given[lo].size() == 1);
    // A wrecked car is nobody's to take.
    flags[hi] = 0; meta[hi] = {};
    run(300);
    put(3, Kind::Vehicle, 0x7000, {13, 0, 0});
    list[lo][3].detail.known |= kCarWrecked | kCarBurning; list[lo][3].detail.on |= kCarWrecked | kCarBurning;
    count[lo] = 4;
    run(300);
    const uint16_t wreck = sid_of(*r.c[hi].core, entity_id(lo_id, 3));
    CHECK(is_entity(wreck) && r.seen(hi, wreck) && (r.seen(hi, wreck)->detail.on & kCarBurning));
    flags[hi] = kFlagVehicle; meta[hi].model2 = 0x7000; meta[hi].car = wreck;
    run(300);
    CHECK(r.c[hi].core->my_car() != wreck && given[lo].size() == 1);
    CHECK(r.seen(lo, hi_id) && r.seen(lo, hi_id)->meta.car == kNoLink); // do not invent vehicle ids for a refused claim
    const ServerStats& st = r.finish();
    CHECK(st.car_handovers == 2 && st.vars_refused >= 3 && st.harm_merged >= 1 && st.stale_owner >= 1);
}

// A passenger state cannot link its puppet to a car on the other side of the street grid.
static void test_passenger_distance() {
    Rig r;
    Vec3 p{150, 0, 0};
    Meta driver, passenger;
    driver.model2 = passenger.model2 = 0x5432;
    passenger.seat = 1;
    auto run = [&](int ms) {
        const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            r.io(0); r.io(1);
            const uint64_t now = now_us();
            r.c[0].core->send_state(now, {}, {}, 0, kFlagVehicle, driver);
            r.c[1].core->send_state(now, p, {}, 0, kFlagVehicle, passenger);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    };
    run(500);
    const uint16_t car = r.c[0].core->my_car(), rider = r.c[1].core->id();
    CHECK(is_entity(car));
    passenger.car = car;
    run(250);
    CHECK(r.seen(0, rider) && r.seen(0, rider)->meta.car == kNoLink);
    p = {4, 0, 0};
    run(350);
    CHECK(r.seen(0, rider) && r.seen(0, rider)->meta.car == car);
}

// A car whose id the server has let go (it stood unlisted too long) is a new car to it: one new id, kept.
static void test_car_of_a_gone_id() {
    Rig r;
    r.hold({0, 0, 0}, {10, 0, 0}, {}, 450);
    Meta m;
    m.model = 0xAA; m.model2 = 0x5000; m.car = 40000; // never given out in this short a session
    std::set<uint16_t> ids;
    const uint64_t until = now_us() + 600'000;
    while (now_us() < until) {
        for (int i = 0; i < 2; ++i) r.io(i);
        r.c[0].core->send_state(now_us(), {0, 0, 0}, {}, 0, kFlagVehicle, m);
        r.c[1].core->send_state(now_us(), {10, 0, 0}, {}, 0, 0);
        if (r.c[0].core->my_car() != kNoLink) ids.insert(r.c[0].core->my_car());
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(ids.size() == 1);
    r.finish();
}

// Twelve street cars taken from one game, which goes on listing them all: none comes back as a second car.
static void test_many_hand_overs() {
    Rig r(5000, [](ServerConfig& sc) { sc.hit_damage = 0; });
    constexpr int n = 12;
    OwnedEntity cars[n];
    const Vec3 pos[2] = {{0, 0, 0}, {5, 0, 0}};
    uint8_t flags[2]{};
    Meta meta[2];
    int lo = 0, count = 0;
    uint64_t next = 0;
    auto run = [&](int ms, const std::function<bool()>& until = {}) {
        const uint64_t from = now_us();
        while (now_us() - from < static_cast<uint64_t>(ms) * 1000 && !(until && until())) {
            const uint64_t now = now_us();
            for (int i = 0; i < 2; ++i) { r.io(i); r.c[i].core->send_state(now, pos[i], {}, 0, flags[i], meta[i]); }
            if (now >= next) { next = now + 50'000; r.c[lo].core->send_entities(now, cars, count); }
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
    };
    run(450);
    lo = r.c[0].core->authority() ? 0 : 1;
    const int hi = 1 - lo;
    const uint16_t owner = r.c[lo].core->id();
    for (int i = 0; i < n; ++i) { cars[i].k = static_cast<uint8_t>(i); cars[i].kind = Kind::Vehicle; cars[i].model = 0x5000 + static_cast<uint64_t>(i); cars[i].pos = {3, static_cast<float>(i) * 0.5f, 0}; }
    count = n;
    run(500);
    std::vector<uint16_t> ids;
    for (int i = 0; i < n; ++i) ids.push_back(sid_of(*r.c[hi].core, entity_id(owner, i)));
    for (int i = 0; i < n; ++i) {
        flags[hi] = kFlagVehicle; meta[hi].model = 0xBB; meta[hi].model2 = cars[i].model; meta[hi].car = ids[static_cast<size_t>(i)];
        run(400, [&] { return r.c[hi].core->my_car() == ids[static_cast<size_t>(i)]; });
        CHECK(is_entity(ids[static_cast<size_t>(i)]) && r.c[hi].core->my_car() == ids[static_cast<size_t>(i)]);
    }
    run(400);
    for (int i = 0; i < n; ++i) CHECK(!r.seen(hi, entity_id(owner, i)));
    CHECK(r.finish().car_handovers == n);
}

// Two passengers who both say the front seat: the first keeps it, the other is shown in the next.
static void test_one_to_a_seat() {
    Rig r;
    ClientConfig cc;
    cc.name = "third";
    UdpSocket sock;
    CHECK(sock.open("127.0.0.1", 0));
    const Addr to = r.sa;
    ClientCore third(cc, 990, [&](const uint8_t* d, size_t k) { sock.send(d, k, to); });
    Meta driver, a, b;
    driver.model2 = a.model2 = b.model2 = 0x5432;
    a.seat = b.seat = 1;
    bool a_in = true;
    auto run = [&](int ms) {
        uint8_t buf[2048];
        const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            const uint64_t now = now_us();
            r.io(0); r.io(1);
            third.update(now);
            Addr from;
            for (int k; (k = sock.recv(buf, sizeof buf, from)) >= 0;) third.on_packet(buf, static_cast<size_t>(k), now);
            r.c[0].core->send_state(now, {}, {}, 0, kFlagVehicle, driver);
            r.c[1].core->send_state(now, {1, 0, 0}, {}, 0, a_in ? kFlagVehicle : 0, a_in ? a : Meta{});
            third.send_state(now, {2, 0, 0}, {}, 0, b.car == kNoLink ? 0 : kFlagVehicle, b.car == kNoLink ? Meta{} : b);
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    run(500);
    a.car = r.c[0].core->my_car();
    CHECK(is_entity(a.car) && third.connected());
    run(250);
    b.car = a.car;
    run(350);
    const Replica* pa = r.seen(0, r.c[1].core->id());
    const Replica* pb = r.seen(0, third.id());
    CHECK(pa && pa->meta.car == a.car && pa->meta.seat == 1);
    CHECK(pb && pb->meta.car == a.car && pb->meta.seat == 2);
    a_in = false; // it gets out: the seat the other says is free now
    run(350);
    pb = r.seen(0, third.id());
    CHECK(pb && pb->meta.seat == 1);
    CHECK(r.finish().seats_contested > 0);
}

// A late hit marker may expire. A hit that actually changed health still reaches the victim.
static void test_damage_survives_combat_backlog() {
    Rig r(5000, [](ServerConfig& cfg) { cfg.max_client_kbps = min_client_kbps(cfg.tick_rate); cfg.hit_damage = 1; cfg.regen_per_s = 0; });
    int damage = 0;
    r.c[1].core->set_damage_hook([&](uint8_t, int amount) { damage += amount; });
    r.hold({}, {10, 0, 0}, {}, 550);
    CHECK(r.c[0].core->connected() && r.c[1].core->connected());
    constexpr int n = 36;
    for (int i = 0; i < n; ++i) {
        r.c[0].core->send_fire(now_us(), {}, {1, 0, 0});
        const uint64_t until = now_us() + 58'000;
        while (now_us() < until) {
            r.io(0); r.io(1); // states, and with them the acknowledgments, are delayed
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    r.hold({}, {10, 0, 0}, {}, 4500);
    CHECK(r.c[1].core->health() == 100 - n);
    CHECK(damage == n);
    const auto& st = r.finish();
    CHECK(st.hits == n && st.expired_events > 0); // the attacker's stale markers still expire
}

// A car that just changed hands stays with its new driver for a moment, then may be taken.
static void test_hand_over_hold() {
    Rig r;
    uint8_t flags[2]{};
    Meta meta[2];
    OwnedEntity car;
    bool listed = true;
    const Vec3 pos[2] = {{0, 0, 0}, {5, 0, 0}};
    int lo = 0;
    uint64_t next = 0;
    auto run = [&](int ms, const std::function<bool()>& until = {}) {
        const uint64_t from = now_us();
        while (now_us() - from < static_cast<uint64_t>(ms) * 1000 && !(until && until())) {
            const uint64_t now = now_us();
            for (int i = 0; i < 2; ++i) { r.io(i); r.c[i].core->send_state(now, pos[i], {}, 0, flags[i], meta[i]); }
            if (now >= next) { next = now + 50'000; r.c[lo].core->send_entities(now, &car, listed ? 1 : 0); }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        return (now_us() - from) / 1000;
    };
    run(450);
    lo = r.c[0].core->authority() ? 0 : 1;
    const int hi = 1 - lo;
    car.k = 0; car.kind = Kind::Vehicle; car.model = 0x5000; car.pos = {3, 0, 0};
    run(400);
    const uint16_t id = sid_of(*r.c[hi].core, entity_id(r.c[lo].core->id(), 0));
    CHECK(is_entity(id));
    flags[hi] = kFlagVehicle; meta[hi].model = 0xBB; meta[hi].model2 = 0x5000; meta[hi].car = id;
    run(500, [&] { return r.c[hi].core->my_car() == id; });
    CHECK(r.c[hi].core->my_car() == id);
    listed = false;
    flags[hi] = 0; meta[hi] = {}; // out again at once, and the other player wants it
    run(100);
    flags[lo] = kFlagVehicle; meta[lo].model = 0xAA; meta[lo].model2 = 0x5000; meta[lo].car = id;
    run(500);
    CHECK(r.c[lo].core->my_car() == kNoLink); // not yet, and no other id for it either
    run(2000, [&] { return r.c[lo].core->my_car() == id; });
    CHECK(r.c[lo].core->my_car() == id);
    CHECK(r.finish().car_handovers == 2);
}

// A replica that moves unforeseeably is carried forward for less time, and for longer again once it is steady.
static void test_adaptive_horizon() {
    SealedRig r;
    r.join(3, 1);
    EntityRecord e;
    e.id = 3;
    uint32_t seq = 0;
    auto step = [&](float vx) {
        r.now += 60'000;
        e.pos.x += vx * 0.06f;
        e.vel.x = vx;
        r.deliver(r.snapshot(++seq, 1, &e, 1));
    };
    for (int i = 0; i < 10; ++i) step(10.0f);
    CHECK(r.core.replicas()[3].valid && r.core.replicas()[3].horizon_f == 1.0f);
    for (int i = 0; i < 20; ++i) step(i % 2 ? 25.0f : -25.0f);
    CHECK(r.core.replicas()[3].horizon_f < 0.5f);
    CHECK(r.core.horizon_of(r.core.replicas()[3]) >= ClientCore::kMinHorizon);
    for (int i = 0; i < 70; ++i) step(10.0f);
    CHECK(r.core.replicas()[3].horizon_f > 0.8f);
}

// What closes in fast is shown before it is inside the radius; what is shown stays to 1.2 times it.
static void test_interest_ahead() {
    Rig r(5000, [](ServerConfig& sc) { sc.interest_radius = 400; });
    float x = 450;
    uint64_t last = now_us();
    auto run = [&](int ms, float vx) {
        const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        last = now_us();
        while (now_us() < until) {
            const uint64_t now = now_us();
            x += vx * static_cast<float>(now - last) * 1e-6f;
            last = now;
            for (int i = 0; i < 2; ++i) { r.io(i); r.c[i].core->send_state(now, {i ? x : 0.0f, 0, 0}, {i ? vx : 0.0f, 0, 0}, 0, 0); }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    auto fresh = [&] { const Replica* s = r.seen(0, r.c[1].core->id()); return s && now_us() - s->updated_local_us < 900'000; };
    run(800, 0);
    CHECK(r.c[0].core->connected() && r.c[1].core->connected() && !fresh()); // it stands beyond the radius
    run(500, -50);                                                         // comes in at 50 m/s: 425 m by now
    CHECK(x > 405 && fresh());
    run(800, -50);
    run(1500, 60);                                                         // in, and out again
    CHECK(x > 440 && x < 480);
    run(1500, 0);
    CHECK(fresh());                                                        // stands at the edge: no flicker
    run(1000, 60);
    run(1500, 0);
    CHECK(x > 500 && !fresh());
    CHECK(r.finish().interest_early > 0);
}

// A save hands the saver only what changed: the tick does not copy the world, and the file is whole.
static void test_world_delta() {
    const char* code = R"lua(
        local value = ("x"):rep(4000)
        on("command", function(name, rest)
            if name == "fill" then local a = tonumber(rest); for i = a, a + 127 do save("k" .. i, value) end return true end
            if name == "edit" then save("k7", "changed"); save("k5", nil); return true end
        end)
    )lua";
    const std::string file = temp_dir() + "/delta-world";
    std::remove(file.c_str());
    uint64_t tick_cost = 0;
    {
        Rig r(5000, [&](ServerConfig& c) { c.script_text = code; c.world_file = file; });
        r.hold({1, 2, 3}, {4, 5, 6}, {}, 300);
        // Small handlers leave room for the script's wall-clock limit even under ASan.
        for (int a = 0; a < 4096; a += 128) r.server->command("fill " + std::to_string(a));
        r.server->command("save");
        r.hold({1, 2, 3}, {4, 5, 6}, {}, 600);
        r.server->command("edit");
        r.server->command("set mode z");
        r.server->command("save");
        for (int t = 0; t < 50 && r.logged("saved to") < 2; ++t) r.hold({1, 2, 3}, {4, 5, 6}, {}, 100); // a busy disk takes its time
        CHECK(r.logged("saved to") == 2);
        tick_cost = r.finish().save_tick_us; // the last one, as the server stopped: nothing but where the players are
    }
    CHECK(tick_cost < 3000); // a copy of 16 MB of store would be several milliseconds
    World w;
    CHECK(w.load(file) == World::Load::Ok);
    CHECK(w.store.size() == 4095 && w.store.count("k7") && w.store.at("k7") == "changed" && !w.store.count("k5") && w.store.count("k4095"));
    CHECK(w.vars.count("mode") && w.vars.at("mode") == "z" && w.players.count("r0") && (w.players.at("r0").pos - Vec3{1, 2, 3}).length() < 0.01f);
    std::remove(file.c_str());
}

// A sample's path read between its points, and the replay of one player by another client:
// on foot, at the wheel under an id of its own, the car it leaves, that car again, a car
// someone else left, a ride beside the one it follows, and a new session.
static void test_track_and_replay() {
    {
        Track<int> tr;
        MotionSample s, out;
        const int* x = nullptr;
        bool ahead = false;
        CHECK(!tr.at(5, out, &x, &ahead));
        s.t_us = 1'000'000; s.vel = {10, 0, 0}; tr.push(s, 1);
        s.t_us = 1'100'000; s.pos = {1, 0, 0}; s.heading = 1.0f; tr.push(s, 2);
        CHECK(!tr.push(s, 3) && !tr.at(999'999, out, &x, &ahead));
        CHECK(tr.at(1'050'000, out, &x, &ahead) && *x == 1 && ahead && std::fabs(out.pos.x - 0.5f) < 0.01f && std::fabs(out.heading - 0.5f) < 0.01f);
        CHECK(tr.at(1'100'000, out, &x, &ahead) && *x == 2 && !ahead && tr.at(9'000'000, out, &x, &ahead) && out.pos.x == 1);
        s.t_us = 1'200'000; s.pos = {500, 0, 0}; s.flags = kFlagTeleport; tr.push(s, 4);
        CHECK(tr.at(1'190'000, out, &x, &ahead) && out.pos.x == 1 && tr.at(1'200'000, out, &x, &ahead) && out.pos.x == 500); // a jump is not a path
        tr.trim(1'150'000, 100);
        CHECK(tr.size() == 2 && tr.at(1'150'000, out, &x, &ahead) && *x == 2);
        // A stop that the velocities do not tell of: no swing past it.
        MotionSample a, b;
        a.vel = {30, 0, 0}; b.vel = {30, 0, 0}; b.pos = {0.1f, 0, 0}; b.t_us = 500'000;
        for (float u = 0; u <= 1; u += 0.1f) CHECK(between(a, b, u).x > -0.2f && between(a, b, u).x < 0.4f);
    }
    Rig r;
    ReplayConfig rc;
    rc.delay_s = 0.6f; rc.offset = {2, 0, 0}; rc.drive_s = 0.3f;
    auto rep = std::make_unique<Replay>(rc);
    std::vector<std::string> said;
    auto wire = [&] {
        rep->say = [&](const std::string& t) { said.push_back(t); };
        r.c[1].core->set_record_hook([&](uint16_t id, const Replica& x, uint64_t) { if (id == r.c[0].core->id() && r.c[1].core->clock_ready()) rep->record(x, r.c[1].core->server_time(now_us())); });
    };
    wire();
    Vec3 pos, vel;
    uint8_t flags = 0;
    Meta meta;
    meta.model = 0xAA;
    std::vector<OwnedEntity> list;
    uint64_t next_list = 0, last_us = now_us();
    std::vector<std::pair<uint64_t, float>> truth; // when player 0 was where (x)
    float worst = 0;
    bool compare = false;
    auto run = [&](int ms) {
        const uint64_t until = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < until) {
            for (int i = 0; i < 2; ++i) r.io(i);
            const uint64_t now = now_us();
            pos = pos + vel * (static_cast<float>(now - last_us) * 1e-6f);
            last_us = now;
            truth.push_back({now, pos.x});
            r.c[0].core->send_state(now, pos, vel, 0.5f, flags, meta);
            if (!list.empty() && now >= next_list) { next_list = now + 100'000; r.c[0].core->send_entities(now, list.data(), static_cast<int>(list.size())); }
            ClientCore& c = *r.c[1].core;
            if (c.connected() && !c.clock_ready()) c.send_state(now, {}, {}, 0, 0);
            else if (c.connected()) {
                const Replica& lead = c.replicas()[r.c[0].core->id()];
                if (lead.valid) rep->record(lead, c.server_time(now));
                if (!rep->step(now, c)) c.send_state(now, {}, {}, 0, 0);
                else if (compare) {
                    const uint64_t then = now - 600'000;
                    for (auto it = truth.rbegin(); it != truth.rend(); ++it) if (it->first <= then) { worst = std::max(worst, std::fabs(rep->pos().x - 2 - it->second)); break; }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };
    auto shadow = [&]() -> const Replica& { return r.c[0].core->replicas()[r.c[1].core->id()]; };
    run(400);
    CHECK(rep->mode() == Replay::Mode::Waiting); // 0.6 s have not passed
    run(600);
    CHECK(rep->mode() == Replay::Mode::Foot && shadow().valid && shadow().meta.model == 0xAA && std::fabs(shadow().sample.pos.x - 2) < 0.05f);
    vel = {5, 0, 0}; run(900);
    compare = true; run(700); compare = false;
    CHECK(worst > 0 && worst < 0.3f); // the same path, 0.6 s later
    vel = {}; run(800);
    // At the wheel: the copy drives a car of its own, under an id of its own.
    flags = kFlagVehicle; meta.model2 = 0x4444;
    run(300);
    CHECK(rep->mode() == Replay::Mode::Foot); // not yet
    run(700);
    const uint16_t theirs = r.c[0].core->my_car(), own = r.c[1].core->my_car();
    CHECK(rep->mode() == Replay::Mode::Driving && is_entity(theirs) && is_entity(own) && own != theirs && shadow().meta.model2 == 0x4444 && shadow().meta.car == own);
    // Out again: the copy's car stands where it left it. And in once more: the same car.
    flags = 0; meta.model2 = 0;
    OwnedEntity mine;
    mine.k = kParkedK; mine.kind = Kind::Vehicle; mine.model = 0x4444; mine.pos = pos;
    list = {mine};
    run(1200);
    CHECK(rep->mode() == Replay::Mode::Foot && rep->counts().left == 1 && r.c[1].core->my_car() == own);
    CHECK(r.seen(0, own) && is_parked(r.seen(0, own)->meta) && std::fabs(r.seen(0, own)->sample.pos.x - pos.x - 2) < 0.1f);
    flags = kFlagVehicle; meta.model2 = 0x4444; meta.car = theirs; list.clear();
    run(1200);
    CHECK(rep->mode() == Replay::Mode::Driving && r.c[1].core->my_car() == own && rep->counts().claims == 1 && rep->counts().given == 1 && !r.seen(0, own));
    flags = 0; meta.model2 = 0; meta.car = kNoLink; list = {mine};
    run(1200);
    CHECK(rep->mode() == Replay::Mode::Foot && r.seen(0, own));
    // The player it follows takes the car the copy left: the copy is told, and lists it no more.
    run(1000);
    flags = kFlagVehicle; meta.model2 = 0x4444; meta.car = own;
    run(500);
    CHECK(r.c[0].core->my_car() == own && rep->counts().lost == 1 && r.c[1].core->my_car() == kNoLink);
    run(700);
    CHECK(rep->mode() == Replay::Mode::Driving && is_entity(r.c[1].core->my_car()) && r.c[1].core->my_car() != own); // and drives another one, later
    flags = 0; meta.model2 = 0; meta.car = kNoLink;
    run(1000);
    // A new session of the copy starts from nothing.
    r.rejoin(1, "again");
    rep->reset();
    wire();
    run(300);
    CHECK(rep->mode() == Replay::Mode::Waiting);
    // --take-cars: a car someone left (here the one from before its new session: the server kept it,
    // and it stands nearest) is taken, driven a little, and left again, under its id.
    rc.take_cars = true;
    rep = std::make_unique<Replay>(rc);
    wire();
    mine.gen = 5;
    list = {mine};
    run(3400);
    const uint16_t lent = r.c[1].core->my_car();
    CHECK(rep->mode() == Replay::Mode::Borrowing && is_entity(lent) && rep->counts().given == 1 && shadow().meta.car == lent);
    list.clear(); // (its game sees it gone)
    run(3000);
    CHECK(rep->mode() == Replay::Mode::Foot && rep->counts().left == 1 && r.seen(0, lent) && is_parked(r.seen(0, lent)->meta) && std::fabs(r.seen(0, lent)->sample.pos.x - mine.pos.x - 2) < 0.3f);
    // The one it follows rides as a passenger in a car that stands: the copy sits in it too, in another seat.
    flags = kFlagVehicle; meta.model2 = 0x4444; meta.seat = 1; meta.car = lent;
    run(400);
    CHECK(shadow().valid && r.seen(1, r.c[0].core->id())->meta.car == lent);
    run(500);
    CHECK(rep->mode() == Replay::Mode::Riding && rep->counts().rides == 1 && shadow().meta.car == lent && shadow().meta.seat == 2 && std::fabs(shadow().sample.pos.x - mine.pos.x - 2) < 0.3f);
    for (const std::string& t : said) if (t.empty() || t.size() > 190) CHECK(false);
}

// What a client's game can do, told to the server: the wire, the log, the operator's command.
static void test_ready() {
    ReadyMsg m, back;
    m.token = 5; m.seq = 2; m.r = {ClientKind::Game, true, 1794606036u, kAbleAll, kAblePeds | kAbleCars, kAbleSteering, kAblePeds, 3, 0x1611B03C7B2551EEull};
    uint8_t b[96];
    const size_t n = encode(m, 4, b, sizeof b);
    auto decodes = [&](size_t len) { Reader r(b + kClientPrefix, len - kClientPrefix); return decode(back, r); };
    CHECK(decodes(n) && back.r == m.r && back.token == 5 && back.seq == 2);
    CHECK(!decodes(n - 1));
    b[kClientPrefix + 8] = 3; CHECK(!decodes(n)); // no such kind of client
    b[kClientPrefix + 8] = 1; b[kClientPrefix + 9 + 4 + 3] = 0xFF; CHECK(!decodes(n)); // features nobody has heard of
    CHECK(able_text(0) == "none" && able_text(kAblePeds | kAbleLoading) == "players loading" && able_text(kAbleAll).size() > 100);

    Rig r;
    r.hold({}, {3, 0, 0}, {}, 300);
    Ready q;
    q.kind = ClientKind::Game; q.build = 42; q.on = kAblePeds | kAbleCars | kAbleSteering | kAbleSight; q.can = kAblePeds | kAbleCars | kAbleSteering;
    r.c[0].core->report_ready(q);
    Ready bot;
    bot.kind = ClientKind::Headless;
    r.c[1].core->report_ready(bot);
    r.hold({}, {3, 0, 0}, {}, 300);
    CHECK(r.logged("r0: game build 42; no faults; not in this game: sight") == 1 && r.logged("r1: a client without a game") == 1 && r.logged("lost to faults") == 0);
    r.hold({}, {3, 0, 0}, {}, 900); // (said again: not logged again)
    CHECK(r.logged("game build 42") == 1);
    q.can &= ~kAbleSteering; q.lost = kAbleSteering; q.faults = 3; q.last_fault = 0xABCD; q.proven = kAblePeds;
    r.c[0].core->report_ready(q);
    r.hold({}, {3, 0, 0}, {}, 300);
    CHECK(r.logged("3 native faults, the last in 0x000000000000ABCD") == 1 && r.logged("lost to faults: steering") == 1);
    r.server->command("ready r0");
    r.hold({}, {3, 0, 0}, {}, 200);
    CHECK(r.logged("seen to work: players") == 1 && r.logged("not confirmed yet: cars") == 1 && r.logged("a client without a game") == 1);
    r.server->command("ready nobody");
    q.off = true; q.faults = 4;
    r.hold({}, {3, 0, 0}, {}, 1000);
    r.c[0].core->report_ready(q); // and off, with the goodbye right behind it
    r.c[0].core->update(now_us());
    r.c[0].core->disconnect();
    r.hold({}, {3, 0, 0}, {}, 200);
    CHECK(r.logged("no player 'nobody'") == 1 && r.logged("SWITCHED ITSELF OFF; 4 native faults") == 1);
}

// Several clients of one server, each a player that goes on saying what it was set to say.
// A client can be held: what the server sends it waits, as on a line that stalls.
struct Party {
    struct Player {
        UdpSocket sock;
        std::unique_ptr<ClientCore> core;
        Vec3 pos;
        uint8_t flags = 0;
        Meta meta;
        Detail detail;
        std::vector<OwnedEntity> list;
        bool said = true, held = false, keep_lost = false;
        std::vector<std::vector<uint8_t>> waiting, lost;
        std::function<bool(const std::vector<uint8_t>&)> lose; // packets that do not arrive (kept in `lost` with keep_lost)
        std::vector<Shot> shots;
        std::function<Sight(const LookMsg&)> eyes; // what its game says of walls (none: it is asked in vain)
        int looked = 0;
        void has_game(std::function<Sight(const LookMsg&)> e) {
            Ready q;
            q.kind = ClientKind::Game; q.build = 1; q.on = q.can = kAbleAll;
            core->report_ready(q);
            eyes = std::move(e);
        }
    };
    ServerConfig sc;
    std::unique_ptr<Server> server;
    std::atomic<bool> stop{false};
    std::thread th;
    Addr sa;
    std::vector<std::unique_ptr<Player>> p;
    std::mutex log_mu;
    std::vector<std::string> logs;
    uint64_t next_list = 0;
    explicit Party(int n, const std::function<void(ServerConfig&)>& tweak = {}) {
        sc.bind = "127.0.0.1"; sc.port = 0; sc.max_players = 8; sc.interest_radius = 1000; sc.remember_after_s = 0;
        sc.log = [this](const std::string& line) { std::lock_guard<std::mutex> lock(log_mu); logs.push_back(line); };
        if (tweak) tweak(sc);
        server = std::make_unique<Server>(sc);
        CHECK(server->start());
        th = std::thread([this] { server->run(stop); });
        parse_addr("127.0.0.1", server->port(), sa);
        for (int i = 0; i < n; ++i) { add("p" + std::to_string(i), {static_cast<float>(i) * 3, 0, 0}); run(120); }
    }
    Player& add(const std::string& name, Vec3 pos, const ClientConfig* as = nullptr) {
        p.push_back(std::make_unique<Player>());
        Player& x = *p.back();
        CHECK(x.sock.open("127.0.0.1", 0));
        x.pos = pos;
        ClientConfig cc = as ? *as : ClientConfig{};
        cc.name = name;
        x.core = std::make_unique<ClientCore>(cc, now_us() ^ (p.size() << 40), [&x, a = sa](const uint8_t* d, size_t k) { x.sock.send(d, k, a); });
        x.core->set_shot_hook([&x](const Shot& s, uint64_t) { x.shots.push_back(s); });
        return x;
    }
    ClientCore& c(int i) { return *p[static_cast<size_t>(i)]->core; }
    Player& operator[](int i) { return *p[static_cast<size_t>(i)]; }
    void run(int ms, const std::function<bool()>& until = {}) {
        uint8_t buf[2048];
        Addr from;
        const uint64_t end = now_us() + static_cast<uint64_t>(ms) * 1000;
        while (now_us() < end && !(until && until())) {
            const uint64_t now = now_us();
            const bool lists = now >= next_list;
            if (lists) next_list = now + 50'000;
            for (auto& x : p) {
                for (int k; (k = x->sock.recv(buf, sizeof buf, from)) >= 0;) x->waiting.emplace_back(buf, buf + k);
                if (!x->held) { for (const auto& b : x->waiting) { if (x->lose && x->lose(b)) { if (x->keep_lost) x->lost.push_back(b); } else x->core->on_packet(b.data(), b.size(), now); } x->waiting.clear(); }
                x->core->update(now);
                if (x->eyes) x->core->answer_looks(now, 12, [&](const LookMsg& m) { ++x->looked; return x->eyes(m); });
                if (!x->said) continue;
                x->core->send_state(now, x->pos, {}, 0, x->flags, x->meta, x->detail);
                if (lists && !(x->flags & kFlagAway)) x->core->send_entities(now, x->list.data(), static_cast<int>(x->list.size()));
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    int logged(const std::string& part) {
        std::lock_guard<std::mutex> lock(log_mu);
        return static_cast<int>(std::count_if(logs.begin(), logs.end(), [&](const std::string& l) { return l.find(part) != std::string::npos; }));
    }
    // The player `who` as `viewer` is shown it (null: not shown).
    const Replica* seen(int viewer, int who) { return shown(c(viewer), c(who).id()); }
    int ends(int i, ShotKind k) { const auto& s = p[static_cast<size_t>(i)]->shots; return static_cast<int>(std::count_if(s.begin(), s.end(), [&](const Shot& x) { return x.kind == k; })); }
    const ServerStats& finish() { if (th.joinable()) { stop = true; th.join(); } return server->stats(); }
    ~Party() { finish(); }
};
static bool near_to(Vec3 a, Vec3 b, float m = 0.1f) { return (a - b).length() < m; }

// The world's file: a newer version's is not touched, an older one is kept as it was before
// it is written anew, and a damaged one is never written over without a whole copy of it.
static void test_world_format() {
    const std::string dir = temp_dir() + "/fmt";
    std::filesystem::create_directory(dir);
    const std::string f = dir + "/world";
    auto put = [&](const std::string& text) { std::ofstream(f, std::ios::trunc | std::ios::binary) << text; };
    auto start = [&](std::string* why = nullptr) {
        ServerConfig sc;
        sc.bind = "127.0.0.1"; sc.port = 0; sc.world_file = f;
        Server s(sc);
        const bool ok = s.start();
        if (why) *why = s.error();
        if (ok) { std::atomic<bool> stop{true}; s.run(stop); } // and it saves as it stops
        return ok;
    };
    std::string why;
    const std::string newer = "mpworld 4\nplayer a 1 2 3 0 100 5 9 - 0 something=new\nend 2\n";
    put(newer);
    CHECK(World{}.load(f) == World::Load::Newer && !start(&why) && why.find("newer version") != std::string::npos && slurp(f) == newer);
    // Format 2: read, kept as PATH.v2, and written in the new one.
    const std::string key(64, 'b');
    const std::string v2 = "mpworld 2\nplayer a 1 2 3 0.5000 80 12.5 99 " + key + "\nplayer b 4 5 6 0 100 1.0 7\nvar time 12:00\nstore k v\nend 5\n";
    put(v2);
    World w;
    CHECK(w.load(f) == World::Load::Ok && w.file_version == 2 && w.players["a"].owner == key && w.players["b"].owner.empty() && w.players["a"].has_home && near_to(w.players["a"].home, {1, 2, 3}));
    CHECK(start() && slurp(f + ".v2") == v2 && slurp(f).find("mpworld 3\n") == 0);
    World again;
    CHECK(again.load(f) == World::Load::Ok && again.file_version == 3 && again.players.size() == 2 && again.players["a"].owner == key && again.players["a"].health == 80 && again.vars["time"] == "12:00" && again.store["k"] == "v");
    CHECK(start() && !std::filesystem::exists(f + ".v3") && !std::filesystem::exists(f + ".v2.2")); // nothing to keep the second time
    // Another world's: the world it is in, and its last place in world 0.
    again.players["a"].world = 7; again.players["a"].home = {-5, -6, -7};
    again.players["b"].world = 8; again.players["b"].has_home = false;
    CHECK(again.save(f));
    World third;
    CHECK(third.load(f) == World::Load::Ok && third.players["a"].world == 7 && third.players["a"].has_home && near_to(third.players["a"].home, {-5, -6, -7}) && near_to(third.players["a"].pos, {1, 2, 3}));
    CHECK(third.players["b"].world == 8 && !third.players["b"].has_home);
    // Cut short: the copy is whole, an earlier copy is not written over, and without a copy there is no start.
    const std::string whole = slurp(f), cut1 = whole.substr(0, whole.size() - 8), cut2 = whole.substr(0, whole.size() - 20);
    put(cut1);
    CHECK(start() && slurp(f + ".cut") == cut1);
    put(cut2);
    CHECK(start() && slurp(f + ".cut") == cut1 && slurp(f + ".cut.2") == cut2);
    put(cut2);
    CHECK(start() && !std::filesystem::exists(f + ".cut.3")); // the same one again is kept already
    if (::geteuid() != 0) {
        put(cut1 + "x");
        std::filesystem::permissions(dir, std::filesystem::perms::owner_read | std::filesystem::perms::owner_exec);
        const bool ok = start(&why);
        std::filesystem::permissions(dir, std::filesystem::perms::owner_all);
        CHECK(!ok && why.find("no copy of it could be made") != std::string::npos && slurp(f) == cut1 + "x");
    }
}

// The table of players holds so many: the autosave, a player leaving and the next start agree
// on who is in it, and nobody who is here is the one to give way.
static void test_player_cap() {
    const std::string f = temp_dir() + "/cap-world";
    {
        World w;
        SavedPlayer sp;
        for (size_t i = 0; i < World::kMaxPlayers; ++i) { sp.last_seen = 1000 + i; w.players["x" + std::to_string(i)] = sp; }
        CHECK(w.save(f));
    }
    {
        Party g(1, [&](ServerConfig& c) { c.world_file = f; });
        g.run(200);
        g.server->command("save");
        g.run(3000, [&] { return g.logged("saved to") == 1; });
        World w; // what a crash now would leave
        CHECK(w.load(f) == World::Load::Ok && w.players.size() == World::kMaxPlayers && w.players.count("p0") && !w.players.count("x0") && w.players.count("x1"));
        g.add("x1", {30, 0, 0}); // the one seen longest ago comes back,
        g.run(300);
        g.add("new", {40, 0, 0}); // and another new one: it is not x1 that goes
        g.run(300);
    }
    World w;
    CHECK(w.load(f) == World::Load::Ok && w.players.size() == World::kMaxPlayers && w.players.count("p0") && w.players.count("new") && w.players.count("x1") && !w.players.count("x2") && w.players.count("x3"));
    // A file with more than that keeps those seen last.
    {
        FILE* out = std::fopen(f.c_str(), "w");
        std::fputs("mpworld 3\n", out);
        const size_t n = 2 * World::kMaxPlayers + 500;
        for (size_t i = 0; i < n; ++i) std::fprintf(out, "player y%zu 1 2 3 0 100 1 %zu - 0\n", i, 10 + (i * 7919) % n);
        std::fprintf(out, "end %zu\n", n + 1);
        std::fclose(out);
    }
    World big;
    CHECK(big.load(f) == World::Load::Ok && big.players.size() == World::kMaxPlayers);
    uint64_t oldest = UINT64_MAX;
    for (const auto& [name, p] : big.players) oldest = std::min(oldest, p.last_seen);
    CHECK(oldest == 10 + World::kMaxPlayers + 500);
    std::remove(f.c_str());
}

// Back to the world it left only if a script keeps that one open; otherwise to its last place in world 0.
static void test_worlds_saved() {
    const std::string f = temp_dir() + "/worlds-world";
    std::remove(f.c_str());
    const char* code = R"lua(
        on("start", function() log("kept", world_keep(5), world_keep(900)) end)
        on("command", function(name, rest) if name == "close" then world_keep(5, false) return true end end)
    )lua";
    auto tweak = [&](ServerConfig& c) { c.world_file = f; c.script_text = code; };
    {
        Party g(2, tweak);
        g[0].pos = {10, 20, 30}; g[1].pos = {-10, 0, 1};
        g.run(400);
        g.server->command("world p0 5"); g.server->command("world p1 6");
        g.run(400);
        g[0].pos = {500, 500, 5}; g[1].pos = {600, 600, 6};
        g.run(400);
        CHECK(g.c(0).world() == 5 && g.c(1).world() == 6 && g.logged("kept true false") == 1);
    }
    {
        Party g(2, tweak);
        CHECK(g.c(0).world() == 5 && g.c(0).has_spawn() && near_to(g.c(0).spawn_pos(), {500, 500, 5}));
        CHECK(g.c(1).world() == 0 && g.c(1).has_spawn() && near_to(g.c(1).spawn_pos(), {-10, 0, 1}));
        g[0].pos = {510, 500, 5}; g[1].pos = {-11, 0, 1};
        g.run(400);
        g.c(0).disconnect();
        g.run(100);
        g.server->command("close");
        g.run(100);
        g.p.erase(g.p.begin());
        g.add("p0", {});
        g.run(300);
        CHECK(g.c(1).world() == 0 && near_to(g.c(1).spawn_pos(), {10, 20, 30}));
    }
    std::remove(f.c_str());
}

// A projectile's end is said until it is answered, and reaches the others whatever is lost.
static void test_projectile_end() {
    { // the wire
        uint8_t b[256];
        ProjectileMsg m{5, 9, 3, ShotKind::Lost, 0, 0x77, {1, 2, 3}, {}}, back;
        const size_t n = encode(m, 1, b, sizeof b);
        Reader r(b + kClientPrefix, n - kClientPrefix);
        CHECK(n && decode(back, r) && back.kind == ShotKind::Lost && back.pid == 3);
        m.aux = 1;
        CHECK(!encode(m, 1, b, sizeof b)); // only an explosion has a type
        AnswerMsg a{Answered::Projectile, 9, 1}, ab;
        size_t k = encode(a, b, sizeof b);
        Reader ra(b + kPrefix, k - kPrefix);
        CHECK(decode(ab, ra) && ab.what == Answered::Projectile && ab.seq == 9 && ab.result == 1);
        a.result = 2; k = encode(a, b, sizeof b);
        Reader rb(b + kPrefix, k - kPrefix);
        CHECK(!decode(ab, rb));
    }
    Party g(2, [](ServerConfig& c) { c.regen_per_s = 0; });
    g[0].pos = {0, 0, 0}; g[1].pos = {10, 0, 0};
    g.run(400);
    // Three copies of the end are lost on the way to the server: the fourth does it, once.
    g.c(0).send_projectile(1, ShotKind::Flying, 0, 0x77, {1, 0, 0}, {10, 0, 0});
    g.run(60);
    g.c(0).send_projectile(1, ShotKind::Exploded, 3, 0x77, {9, 0, 0}, {});
    g[0].said = false; // (nothing else is sent meanwhile: what is lost is the end)
    g.c(0).lose_next(3);
    g.run(250);
    CHECK(g.ends(1, ShotKind::Exploded) == 0);
    g.run(300);
    CHECK(g.ends(1, ShotKind::Exploded) == 1 && g[1].shots.back().aux == 3 && g[1].shots.back().pid == 1 && g.c(1).health() == 50);
    g[0].said = true;
    // Said twice by its game, and a step of its flight that comes after: neither shows it again.
    g.c(0).send_projectile(1, ShotKind::Exploded, 3, 0x77, {9, 0, 0}, {});
    g.run(300);
    CHECK(g.ends(1, ShotKind::Exploded) == 1 && g.c(1).health() == 50);
    // Its game cannot say what became of it: the others let it go, and nobody is hurt.
    g.c(0).send_projectile(2, ShotKind::Flying, 0, 0x77, {1, 0, 0}, {10, 0, 0});
    g.run(60);
    g.c(0).send_projectile(2, ShotKind::Lost, 0, 0x77, {10, 0, 0}, {});
    g.run(200);
    CHECK(g.ends(1, ShotKind::Lost) == 1 && g.c(1).health() == 50);
    // The viewer's line stalls just then: it hears of the end afterwards all the same.
    g.c(0).send_projectile(3, ShotKind::Flying, 0, 0x77, {1, 0, 0}, {10, 0, 0});
    g.run(60);
    g[1].held = true;
    g.c(0).send_projectile(3, ShotKind::Ended, 0, 0x77, {5, 0, 0}, {});
    g.run(300);
    CHECK(g.ends(1, ShotKind::Ended) == 0);
    g[1].held = false;
    g.run(200);
    CHECK(g.ends(1, ShotKind::Ended) == 1);
    // It flew, and its thrower died before it blew up: it still does.
    g.c(0).send_projectile(4, ShotKind::Flying, 0, 0x77, {1, 0, 0}, {10, 0, 0});
    g.run(60);
    g.server->command("health p0 0");
    g.run(100);
    g.c(0).send_projectile(4, ShotKind::Exploded, 0, 0x77, {9, 0, 0}, {});
    g.run(200);
    CHECK(g.ends(1, ShotKind::Exploded) == 2 && g.c(1).health() == 0);
    // Two in the air at once are both shown (they travel in one packet).
    g.run(6000, [&] { return g.c(0).health() == 100 && g.c(1).health() == 100; });
    g[1].shots.clear();
    for (int i = 0; i < 10; ++i) { g.c(0).send_projectile(static_cast<uint8_t>(10 + i % 2), ShotKind::Flying, 0, 0x77, {1, 0, 0}, {1, 0, 0}); g.run(32); }
    std::set<int> pids;
    for (const Shot& s : g[1].shots) if (s.kind == ShotKind::Flying) pids.insert(s.pid);
    CHECK(pids.size() == 2);
    CHECK(g.finish().blasts == 2);
}

// Between two worlds a player is nowhere: what it says before its game has heard of the move
// is of the world it left, and nothing there or in the new one touches it until it arrives.
static void test_world_step() {
    const char* code = R"lua(on("arrive", function(id, w) log("arrived", player(id).name, w) end))lua";
    Party g(3, [&](ServerConfig& c) { c.script_text = code; c.regen_per_s = 0; });
    g[0].pos = {0, 0, 0}; g[1].pos = {10, 0, 0}; g[2].pos = {20, 5, 0};
    g.run(500);
    g.server->command("world p2 4");
    g.run(400);
    CHECK(g.c(2).world() == 4 && g.c(2).epoch() == 1 && g.logged("arrived p2 4") == 1 && !g.seen(0, 2));
    // Player 1 is sent after it, and does not hear so: its line has stalled.
    g[1].held = true;
    g.server->command("world p1 4");
    g.run(300);
    CHECK(!g.seen(0, 1) && !g.seen(2, 1) && g.logged("arrived p1") == 0); // in neither
    CHECK(g.c(0).health() == 100);
    g.c(1).send_fire(now_us(), {10, 0, 0}, {-1, 0, 0}); // it still sees player 0 in front of it
    g.c(0).send_fire(now_us(), {0, 0, 0}, {1, 0, 0});
    g.c(1).send_projectile(1, ShotKind::Flying, 0, 0x77, {10, 0, 0}, {1, 0, 0});
    OwnedEntity car;
    car.k = kParkedK; car.gen = 1; car.kind = Kind::Vehicle; car.model = 0x99; car.pos = {12, 0, 0};
    g[1].list = {car}; // and lists the car it stands beside there
    g.run(400);
    CHECK(g.c(0).health() == 100 && g[2].shots.empty() && g.c(2).live().empty());
    g[1].list.clear();
    // It hears, and its game loads the place: not there yet.
    g[1].flags = kFlagAway;
    g[1].held = false;
    g.run(300);
    CHECK(g.c(1).world() == 4 && g.c(1).health() == 100 && !g.seen(2, 1) && g.logged("arrived p1") == 0 && g.c(1).live().empty());
    g[1].flags = 0; g[1].pos = {3000, 5, 0}; // set down somewhere else altogether
    g[2].pos = {3010, 5, 0};
    g.run(400);
    CHECK(g.logged("arrived p1 4") == 1 && g.seen(2, 1) && near_to(g.seen(2, 1)->sample.pos, {3000, 5, 0}) && g.seen(1, 2) && !g.seen(0, 1));
    // There and back again at once: those it left see it go and come.
    g.server->command("world p1 0"); g.server->command("world p1 4");
    g.run(500);
    CHECK(g.c(1).epoch() == 3 && g.c(1).world() == 4 && g.seen(2, 1) && g.logged("arrived p1 0") == 0);
    CHECK(g.finish().stale_epoch > 0);
}

// The host stays the host: through a short loading screen, and whoever else comes.
static void test_host_stays() {
    Party g(2, [](ServerConfig& c) { c.host_grace_s = 1; });
    g.run(300);
    CHECK(g.c(0).host() && !g.c(1).host());
    g.c(0).disconnect();
    g.run(300);
    CHECK(g.c(1).host()); // at once
    g.p.erase(g.p.begin());
    g.add("early", {20, 0, 0}); // takes the first place, not the clock
    g.run(500);
    CHECK(g.c(1).id() < g.c(0).id() && g.c(0).host() && !g.c(1).host());
    g[0].flags = kFlagAway;
    g.run(500);
    CHECK(g.c(0).host());
    g[0].flags = 0;
    g.run(400);
    CHECK(g.c(0).host());
    g[0].flags = kFlagAway;
    g.run(1600);
    CHECK(!g.c(0).host() && g.c(1).host()); // too long
    g[0].flags = 0;
    g.run(600);
    CHECK(!g.c(0).host() && g.c(1).host()); // and it does not come back by itself
    // A client without a game gives way to one with: it has no clock.
    Ready bot;
    bot.kind = ClientKind::Headless;
    g.c(1).report_ready(bot);
    g.run(600);
    CHECK(g.c(0).host() && !g.c(1).host());
}

// Turned away at the door: nobody hears of it, nothing is kept, and it is told why.
static void test_turned_away() {
    const std::string f = temp_dir() + "/door-world";
    std::remove(f.c_str());
    const char* code = R"lua(
        local n = 0
        on("join", function(id)
            if player(id).name ~= "bad" then return end
            n = n + 1
            log("at the door", n)
            mark_set(1, "point", 1, 2, 3, 1, "x", 0, id)
            return false, "not tonight"
        end)
        on("leave", function(id, name) log("left", name) end)
    )lua";
    {
        Party g(1, [&](ServerConfig& c) { c.script_text = code; c.world_file = f; c.max_players = 2; });
        auto& bad = g.add("bad", {5, 0, 0});
        g.run(500);
        CHECK(bad.core->rejected() && bad.core->refusal() == Refusal::Script && bad.core->refusal_line() == "not tonight" && g.logged("at the door 1") == 1);
        CHECK(g.c(0).connected() && !g.c(0).replicas()[1].joined && g.logged("left bad") == 0 && g.logged("bad joined") == 0);
        g.server->command("marks");
        auto& good = g.add("good", {5, 0, 0});
        g.run(300);
        CHECK(g.logged("0 marks") == 1 && good.core->connected() && g.c(0).replicas()[good.core->id()].name == "good");
        auto& late = g.add("late", {6, 0, 0});
        g.run(300);
        CHECK(late.core->rejected() && late.core->refusal() == Refusal::Full && late.core->refusal_line().find("full") != std::string::npos);
        CHECK(g.finish().peak_players == 2);
    }
    World w;
    CHECK(w.load(f) == World::Load::Ok && w.players.count("good") && !w.players.count("bad"));
    std::remove(f.c_str());
}

// One client stops, is hurt, loses what it owned to others and has its seat asked for, and goes
// on: the server, its own game and a third player all end with the same picture.
static void test_paused_client() {
    Party g(4, [](ServerConfig& c) { c.regen_per_s = 0; c.away_safe = false; c.authority_radius = 2000; });
    g.run(400);
    // 0 drives, 1 rides in the front seat; the car 1 left stands by; 1's game then stops.
    Meta drive;
    drive.model = 1; drive.model2 = 0x5432;
    g[0].flags = kFlagVehicle; g[0].meta = drive;
    g.run(300);
    const uint16_t car = g.c(0).my_car();
    OwnedEntity left;
    left.k = kParkedK; left.gen = 1; left.kind = Kind::Vehicle; left.model = 0x9000; left.pos = {8, 4, 0};
    g[1].list = {left};
    Meta ride;
    ride.model = 2; ride.model2 = 0x5432; ride.car = car; ride.seat = 1;
    g[1].flags = kFlagVehicle; g[1].meta = ride;
    g[3].pos = {1, 30, 0};
    g.run(400);
    const uint16_t stood = sid_of(g.c(3), {g.c(1).id(), kParkedK});
    CHECK(is_entity(car) && is_entity(stood) && g.seen(3, 1) && g.seen(3, 1)->meta.car == car && g.seen(3, 1)->meta.seat == 1 && g.c(1).ride() == car && g.c(1).seat() == 1);
    int damage = 0, others = 0;
    g.c(1).set_damage_hook([&](uint8_t, int d) { damage += d; });
    g[1].held = true;                         // it hears nothing,
    g[1].flags = kFlagAway;                   // and what its stopped game repeats is of no car at all
    g[1].meta = {}; g[1].meta.model = 2;
    g.run(300);
    CHECK(g.seen(3, 1) && g.seen(3, 1)->meta.car == car && g.seen(3, 1)->meta.seat == 1 && (g.seen(3, 1)->sample.flags & kFlagVehicle));
    for (int i = 0; i < 3; ++i) { g.c(3).send_fire(now_us(), {3, 30, 0}, {0, -1, 0}); g.run(80); }
    Meta take;
    take.model = 3; take.model2 = 0x9000; take.car = stood;
    g[2].flags = kFlagVehicle; g[2].pos = {8, 4, 0}; g[2].meta = take; // another drives off in the car it left
    g.run(400);
    CHECK(g.c(2).my_car() == stood);
    uint8_t given = 99;
    g.c(3).set_seat_hook([&](uint16_t, uint8_t s) { given = s; ++others; });
    g[3].pos = {1, 1, 0}; g[3].flags = kFlagVehicle; g[3].meta = ride; g[3].meta.model = 4; // and another wants its seat
    g.run(400);
    CHECK(others == 1 && given == 2 && g.seen(0, 3) && g.seen(0, 3)->meta.seat == 2 && g.seen(0, 1) && g.seen(0, 1)->meta.seat == 1 && damage == 0);
    // It goes on.
    g[1].held = false; g[1].flags = kFlagVehicle; g[1].meta = ride;
    g.run(500);
    CHECK(damage == 60 && g.c(1).health() == 40);
    for (int v : {0, 2, 3}) CHECK(g.seen(v, 1) && g.seen(v, 1)->meta.car == car && g.seen(v, 1)->meta.seat == 1 && !(g.seen(v, 1)->detail.ped2 & kPedAway));
    CHECK(g.seen(1, 2) && g.seen(1, 2)->meta.car == stood);
    CHECK(!shown(g.c(3), Key{g.c(1).id(), kParkedK}) && !shown(g.c(1), stood) && g.seen(3, 2)->meta.car == stood);
    CHECK(g.c(3).ride() == car && g.c(3).seat() == 2 && g.finish().seats_contested > 0);
}

// Out of the car and gone from the server before its game has listed the car: it stays.
static void test_car_outlives_exit() {
    for (int how = 0; how < 2; ++how) {
        Party g(2);
        Detail d;
        d.known = kCarEngine | kCarLights; d.on = kCarEngine | kCarLights;
        g[0].meta.model = 1; g[0].meta.model2 = 0x4321; g[0].flags = kFlagVehicle; g[0].detail = d;
        g[0].meta.look.known = kLookPaint; g[0].meta.look.primary = 0xFF112233;
        g[0].pos = {5, 5, 0};
        g.run(600);
        const uint16_t car = g.c(0).my_car();
        g[0].flags = 0; g[0].meta = {}; g[0].meta.model = 1; g[0].detail = {}; g[0].pos = {7, 5, 0};
        g.run(60);
        if (how == 0) { g.c(0).disconnect(); g[0].said = false; }
        else g.server->command("world p0 3"); // the same when it goes to another world
        g.run(500);
        const Replica* left = shown(g.c(1), car);
        CHECK(is_entity(car) && left && is_parked(left->meta) && left->meta.owner == kNoLink && left->meta.model == 0x4321 && left->meta.look.primary == 0xFF112233 && near_to(left->sample.pos, {5, 5, 0}));
        g[1].flags = kFlagVehicle; g[1].meta.model2 = 0x4321; g[1].meta.car = car; // and can be driven off
        g.run(300);
        CHECK(g.c(1).my_car() == car);
    }
}

// More want to ride than there are seats: the one too many is told it is in no car.
static void test_seat_told() {
    Party g(1, [](ServerConfig& c) { c.max_players = 20; });
    g[0].flags = kFlagVehicle; g[0].meta.model = 1; g[0].meta.model2 = 0x777;
    g.run(300);
    const uint16_t car = g.c(0).my_car();
    std::vector<int> told(17, -1);
    for (int i = 1; i <= 16; ++i) {
        auto& x = g.add("r" + std::to_string(i), {1, 0, 0});
        x.flags = kFlagVehicle; x.meta.model = 2; x.meta.model2 = 0x777; x.meta.car = car; x.meta.seat = 1;
        x.core->set_seat_hook([&told, i](uint16_t, uint8_t s) { told[static_cast<size_t>(i)] = s; });
        g.run(90);
    }
    g.run(400);
    CHECK(told[1] == -1 && told[2] == 2 && told[15] == 15 && told[16] == 0 && g.c(16).ride() == car && g.c(16).seat() == 0);
    std::set<int> seats;
    for (int i = 1; i <= 15; ++i) if (const Replica* r = g.seen(0, i)) seats.insert(r->meta.seat);
    CHECK(seats.size() == 15);
    // It moves to the seat it was given, as a game does: nothing more to tell.
    g[2].meta.seat = 2; told[2] = -1;
    g.run(300);
    CHECK(told[2] == -1 && g.c(2).seat() == 2);
}

// Area marks see the whole of each step, and a press of the use key is always answered.
static void test_marks_and_uses() {
    const char* code = R"lua(
        on("start", function() mark_set(1, "area", 100, 0, 0, 2, "thin"); mark_set(2, "use", 0, 20, 0, 3, "door") end)
        on("reach", function(id, m) log("reach", player(id).name, m) end)
        local n = 0
        on("use", function(id, m) n = n + 1; log("use", n); if n == 2 then return false end end)
        on("command", function(name) if name == "redo" then mark_set(2, "use", 0, 20, 0, 3, "other door") return true end end)
    )lua";
    Party g(2, [&](ServerConfig& c) { c.script_text = code; });
    g.run(300);
    // Past it at 100 m/s: in on one side, out on the other, between two states 5 m apart.
    for (float x = 82.5f; x < 120; x += 5) { // (a step of 5 m over a mark 4 m wide)
        if (x == 82.5f) { g[0].pos = {x, 0, 0}; g.run(2200); }
        g[0].pos = {x, 0, 0};
        g.run(50);
    }
    g.run(200);
    CHECK(g.logged("reach p0 1") == 1);
    g[0].pos = {80, 0, 0}; // a jump back over it is not a walk through it
    g.run(2300);
    g[0].pos = {79, 0, 0};
    g.run(200);
    CHECK(g.logged("reach p0 1") == 1);
    g[0].pos = {98.1f, 0, 0}; // standing on its edge, swaying
    g.run(300);
    for (int i = 0; i < 10; ++i) { g[0].pos.x = i % 2 ? 98.1f : 97.9f; g.run(50); }
    CHECK(g.logged("reach p0 1") == 2);

    std::vector<std::pair<int, UseEnd>> ends;
    g.c(0).set_use_hook([&](int m, UseEnd how) { ends.push_back({m, how}); });
    CHECK(!g.c(0).send_use(1) && !g.c(0).send_use(40)); // not a mark to use
    CHECK(g.c(0).send_use(2) && !g.c(0).send_use(2));   // one press at a time
    g.run(250);
    CHECK(ends.size() == 1 && ends[0] == std::make_pair(2, UseEnd::TooFar));
    g[0].pos = {0, 18, 0};
    g.run(2300);
    g.c(0).send_use(2);
    g[0].said = false;
    g.c(0).lose_next(4); // lost four times over: pressed once all the same
    g.run(700);
    g[0].said = true;
    CHECK(ends.size() == 2 && ends[1].second == UseEnd::Done && g.logged("use 1") == 1 && g.logged("use 2") == 0);
    g[0].held = true;  // the answers are lost: asked again, answered the same, done once
    g.c(0).send_use(2);
    g.run(400);
    g[0].held = false;
    g.run(200);
    CHECK(ends.size() == 3 && ends[2].second == UseEnd::Refused && g.logged("use 2") == 1 && g.logged("use 3") == 0);
    g.c(0).send_use(2);
    g.run(120);
    g.c(0).send_use(2);
    g.run(250);
    CHECK(ends.size() == 5 && ends[3].second == UseEnd::Done && ends[4].second == UseEnd::TooSoon);
    // The mark is another one by the time the press comes in.
    g[0].held = true;
    g.server->command("redo");
    g.run(200);
    g.c(0).send_use(2);
    g.run(200);
    g[0].held = false;
    g.run(200);
    CHECK(ends.size() == 6 && ends[5].second == UseEnd::Gone && g.c(0).marks().at(2).label == "other door" && g.logged("use 4") == 0);
    g[0].flags = kFlagDead;
    g.run(200);
    g.c(0).send_use(2);
    g.run(200);
    CHECK(ends.size() == 7 && ends[6].second == UseEnd::NotNow);
    g[0].held = true; // no answer ever comes
    g.c(0).send_use(2);
    g.run(2300);
    CHECK(ends.size() == 8 && ends[7].second == UseEnd::NoAnswer);
}

// What a tick spends on scripts and on reading packets has a limit; the players come first.
static void test_tick_budgets() {
    { // a budget too small for one whole update is refused, with the least that will do
        ServerConfig sc;
        sc.bind = "127.0.0.1"; sc.port = 0; sc.max_client_kbps = min_client_kbps(60) - 1;
        Server s(sc);
        CHECK(!s.start() && s.error().find(std::to_string(min_client_kbps(60))) != std::string::npos);
        sc.max_client_kbps++;
        Server t(sc);
        CHECK(t.start() && min_client_kbps(30) < min_client_kbps(60) && kMinTickBytes <= static_cast<size_t>(min_client_kbps(60)) * 125 / 60);
    }
    { // scripts: 40 events of 8 ms each are told over many ticks, in order, and no tick is long
        const char* code = R"lua(
            local n, order = 0, true
            on("hit", function() local t = now(); while now() - t < 0.008 do end; n = n + 1 end)
            on("leave", function(id, name) log("told", n, name) end)
            on("second", function() end)
        )lua";
        Party g(3, [&](ServerConfig& c) { c.script_text = code; c.hit_damage = 0; c.regen_per_s = 0; });
        g[0].pos = {0, 0, 0}; g[1].pos = {10, 0, 0}; g[2].pos = {5, 50, 0};
        g.run(400);
        for (int i = 0; i < 20; ++i) { g.c(0).send_fire(now_us(), {0, 0, 0}, {1, 0, 0}); g.c(1).send_fire(now_us(), {10, 0, 0}, {-1, 0, 0}); g.run(55); }
        g.c(2).disconnect();
        g.run(1500, [&] { return g.logged("told") == 1; });
        g.server->command("scripts");
        g.run(200);
        CHECK(g.logged("told 40 p2") == 1 && g.logged("hit: 40 times") == 1 && g.c(0).connected());
        const ServerStats& st = g.finish();
        CHECK(st.hits == 40 && st.script_max_us < 40'000 && st.script_us >= 40 * 7'500);
    }
    { // a flood from one place: the others' updates keep coming
        Party g(2);
        g.run(300);
        int updates = 0;
        uint64_t last = now_us(), worst = 0;
        g.c(1).set_record_hook([&](uint16_t, const Replica&, uint64_t) { const uint64_t t = now_us(); worst = std::max(worst, t - last); last = t; ++updates; });
        std::atomic<bool> done{false};
        std::thread flood([&] {
            UdpSocket raw;
            raw.open("127.0.0.1", 0);
            uint8_t junk[200] = {kMagic & 0xFF, kMagic >> 8, kProtocol, static_cast<uint8_t>(Msg::State), 0, 0};
            while (!done) { for (int i = 0; i < 64; ++i) raw.queue(junk, sizeof junk, g.sa); raw.flush(); }
        });
        last = now_us();
        const uint64_t until = now_us() + 1'500'000;
        float x = 0;
        while (now_us() < until) { g[0].pos.x = (x += 0.05f); g.run(8); }
        done = true;
        flood.join();
        CHECK(g.c(0).connected() && g.c(1).connected() && updates > 20 && worst < 400'000 && g.seen(1, 0));
        const ServerStats& st = g.finish();
        CHECK(st.flood_drops > 1000);
        std::printf("note: flood of %llu packets, %llu not opened, %d updates meanwhile, the longest gap %.0f ms\n", static_cast<unsigned long long>(st.pkts_in), static_cast<unsigned long long>(st.flood_drops), updates, static_cast<double>(worst) / 1000.0);
    }
}

// "Sent" is the server's word that it took the line. Who was not sent it is counted and said.
static void test_chat_missed() {
    Party g(2);
    g.run(300);
    std::vector<std::pair<ChatEnd, int>> ends;
    g.c(0).set_chat_end_hook([&](ChatEnd how, int missed) { ends.push_back({how, missed}); });
    CHECK(g.c(0).send_chat("hello"));
    g.run(300);
    CHECK(ends.size() == 1 && ends[0] == std::make_pair(ChatEnd::Sent, 0));
    g[1].held = true;
    for (int i = 0; i < 40; ++i) g.server->command("tell p1 line " + std::to_string(i));
    g.run(1000);
    CHECK(g.c(0).send_chat("anyone?"));
    g.run(300);
    CHECK(ends.size() == 2 && ends[1] == std::make_pair(ChatEnd::Sent, 1) && g.logged("p1 is not sent chat") == 1);
    g.server->command("players");
    g.run(100);
    CHECK(g.logged("1 chat lines not sent to it") == 1 && g.finish().chat_missed == 1);
}

// What the plugin keeps for its next frame, however long that takes (native/logic.hpp).
static void test_plugin_boxes() {
    vmp::HarmBox harm;
    for (int round = 0; round < 50; ++round) // a loading screen's worth: far more than the 256 it used to keep
        for (int k = 0; k < kParkedK; ++k) harm.add(k, 1, 7, 1, 200 - round - 1);
    harm.add(3, 1, 8, kHarmKill, 0);
    harm.add(3, 1, 9, 1, -1); // what comes after a kill does not undo it
    harm.add(5, 2, 9, 4, 96); // another ped has that index now: what was done to the old one is not done to it
    harm.add(-1, 0, 0, 5, 5); harm.add(kMaxOwned, 0, 0, 5, 5);
    int seen = 0;
    harm.take([&](int k, const vmp::HarmIn& h) {
        ++seen;
        if (k == 3) CHECK(h.kill && h.attacker == 9 && h.hp == 0);
        else if (k == 5) CHECK(!h.kill && h.gen == 2 && h.amount == 4 && h.hp == 96);
        else CHECK(!h.kill && h.amount == 50 && h.hp == 150 && h.gen == 1);
    });
    CHECK(seen == kParkedK);
    harm.take([&](int, const vmp::HarmIn&) { ++seen; });
    CHECK(seen == kParkedK); // once
    for (int i = 0; i < 100; ++i) harm.add(1, 1, 2, 3, -1); // a server that was never told its health: the sum, and a sum is no kill
    harm.take([&](int, const vmp::HarmIn& h) { CHECK(h.amount == 300 && !h.kill && h.hp == -1); });

    vmp::GivenBox given;
    for (int k = 0; k < kParkedK; ++k) given.add(k, 1, static_cast<uint16_t>(kEntityBase + k), 4);
    given.add(2, 2, kEntityBase + 500, 6);
    seen = 0;
    given.take([&](int k, const vmp::GivenIn& g) {
        ++seen;
        if (k == 2) CHECK(g.gen == 2 && g.id == kEntityBase + 500 && g.holder == 6);
        else CHECK(g.gen == 1 && g.id == kEntityBase + k && g.holder == 4);
    });
    CHECK(seen == kParkedK);
}

// A pretend car: what the game's natives would make of the work, to compare with what its own game says.
static void test_car_work() {
    struct Car { uint8_t on = 0, open = 0, broken = 0, tyres = 0, windows = 0; int health = 1000, engine = 1000; uint32_t paint = 0; int repairs = 0; };
    const vmp::CarCan all{true, true, true, true};
    const auto work = [&](Car& c, vmp::CarShown& shown, const Detail& d, const VehicleLook& l) {
        const vmp::CarWork w = vmp::car_work(shown, d, l, all);
        if (w.repair) { c.repairs++; c.broken = c.tyres = c.windows = c.open = 0; c.health = c.engine = 1000; c.on = kCarEngine; } // (a repair may start it, shut its doors ...)
        if (w.wreck) { c.on = kCarWrecked; c.health = c.engine = 0; }
        if (w.burn) { c.on |= kCarBurning; c.engine = 0; }
        c.on = static_cast<uint8_t>((c.on & ~w.switches) | (w.then.on & w.switches));
        c.tyres |= w.burst; c.windows |= w.smash; c.broken |= w.tear;
        c.open = static_cast<uint8_t>((c.open | w.open) & ~w.shut & ~w.tear);
        if (w.health) c.health = w.then.look.health;
        if (w.engine) c.engine = w.then.look.engine;
        if (w.primary) c.paint = w.then.look.primary;
        shown = w.then;
        CHECK(!vmp::car_work(shown, d, l, all).any()); // done is done
    };
    const uint8_t kAll = kCarEngine | kCarLights | kCarSiren | kCarHorn | kCarDoors | kCarWrecked | kCarBurning;
    std::mt19937 rng(7);
    Car car;
    vmp::CarShown shown;
    Detail d;
    VehicleLook l;
    d.known = kAll;
    constexpr uint8_t kAllLooks = kLookPaint | kLookHealth | kLookBroken | kLookTyres | kLookWindows | kLookEngine;
    l.known = kAllLooks;
    l.health = l.engine = 1000; l.primary = 5;
    int wrong = 0;
    for (int i = 0; i < 20000; ++i) { // any state after any other: the car ends up as it is over there
        switch (rng() % 11) {
        case 9: l.engine = static_cast<uint16_t>(rng() % 101 * 10); break;
        case 10: d.on = static_cast<uint8_t>(kCarEngine | kCarBurning); break;
        case 0: l.broken = static_cast<uint8_t>(rng() & 0x3F); break;
        case 1: l.tyres = static_cast<uint8_t>(rng()); break;
        case 2: l.windows = static_cast<uint8_t>(rng()); break;
        case 3: l.health = static_cast<uint16_t>(rng() % 101 * 10); break;
        case 4: d.open = static_cast<uint8_t>(rng() & 0x3F); break;
        case 5: d.on = static_cast<uint8_t>(rng() & (kCarEngine | kCarLights | kCarSiren)); break;
        case 6: d.on = kCarWrecked; break;
        case 7: l = VehicleLook{}; l.known = kAllLooks; l.health = l.engine = 1000; l.primary = static_cast<uint32_t>(1 + rng() % 9); d.on = kCarEngine; d.open = 0; break; // from the workshop
        default: break;
        }
        work(car, shown, d, l);
        const bool wreck = d.on & kCarWrecked;
        if (car.broken != l.broken || car.tyres != l.tyres || car.windows != l.windows || car.open != static_cast<uint8_t>(d.open & ~l.broken) || car.paint != l.primary ||
            car.on != d.on || (!wreck && std::abs(car.health - l.health) >= vmp::kHealthRise) ||
            std::abs(car.engine - (d.on & (kCarWrecked | kCarBurning) ? 0 : l.engine)) >= vmp::kHealthRise) ++wrong;
    }
    CHECK(wrong == 0);

    // Only a thing that is whole again needs the repair; getting worse does not, nor does not being told.
    const auto repairs = [&](const VehicleLook& a, const VehicleLook& b) {
        vmp::CarShown s;
        s = vmp::car_work(s, {}, a, all).then;
        return vmp::car_work(s, {}, b, all).repair;
    };
    VehicleLook a, b;
    a.known = b.known = kLookTyres; a.tyres = 1; b.tyres = 3;
    CHECK(!repairs(a, b) && repairs(b, a));
    a.known = b.known = kLookWindows; a.windows = 1; b.windows = 0;
    CHECK(repairs(a, b) && !repairs(b, a));
    a.known = b.known = kLookHealth; a.health = 500; b.health = 510;
    CHECK(!repairs(a, b)); // the reading, not a repair
    b.health = 900;
    CHECK(repairs(a, b) && !repairs(b, a));
    a = {}; a.known = kLookBroken; a.broken = 2; b = {};
    CHECK(!repairs(a, b)); // it was not said this time
    vmp::CarShown s = vmp::car_work({}, {}, a, all).then;
    s = vmp::car_work(s, {}, b, all).then;
    a.broken = 0;
    CHECK(vmp::car_work(s, {}, a, all).repair); // ... and it is not forgotten either
}

static void test_fate() {
    using vmp::Fate;
    const uint64_t gone = 5'000'000;
    CHECK(vmp::fate(false, 0, gone, gone) == Fate::Lost);                  // the game cannot be asked
    CHECK(vmp::fate(true, 0, gone, gone + 100'000) == Fate::Watch);
    CHECK(vmp::fate(true, 0, gone, gone + 200'000) == Fate::Ended);        // nothing exploded there
    CHECK(vmp::fate(true, gone + 50'000, gone, gone + 50'000) == Fate::Exploded);
    CHECK(vmp::fate(true, gone - 16'000, gone, gone) == Fate::Exploded);   // the blast a frame before it went
    CHECK(vmp::fate(true, gone - 400'000, gone, gone) == Fate::Lost);      // something else was burning there
    CHECK(vmp::blast_reach(0, 0) == 4.0f && vmp::blast_reach(100, 0.033f) > 6.0f && vmp::blast_reach(290, 1) == 12.0f);
}

// A death is shown to the one who died before it is over, however short: the last of the
// health it lost is told in that life's snapshots only.
static void test_death_is_seen() {
    Party g(2, [](ServerConfig& c) { c.hit_damage = 100; c.respawn_ms = 0; c.regen_per_s = 0; });
    g[1].pos = {10, 0, 0};
    int lost = 0;
    std::vector<int> died;
    g.c(1).set_damage_hook([&](uint8_t, int n) { lost += n; });
    g.run(400);
    const uint8_t life = g.c(1).life();
    const auto fire = [&] { g.c(0).send_fire(now_us(), g[0].pos, {1, 0, 0}, 100, 5); };
    g[1].held = true; // its line is bad just then
    fire();
    g.run(400);
    CHECK(g.c(1).life() == life && !g.c(1).dead());
    g[1].held = false;
    bool dead = false;
    g.run(150, [&] { return dead = g.c(1).dead(); });
    CHECK(dead && lost == 100 && g.c(1).life() == life);
    // Its game dies too, and is whole again a while later: only then does the next life begin.
    g[1].flags = kFlagDead;
    g.run(600);
    CHECK(g.c(1).life() == life && g.c(1).dead());
    g[1].flags = 0;
    g.run(200);
    CHECK(static_cast<uint8_t>(life + 1) == g.c(1).life() && g.c(1).health() == 100 && lost == 100);
    // A client with no game has no death of its own to tell of: a moment, and it is back.
    fire();
    g.run(150, [&] { return g.c(1).dead(); });
    CHECK(g.c(1).dead());
    g.run(600);
    CHECK(static_cast<uint8_t>(life + 2) == g.c(1).life() && lost == 200);
    // One whose game is loading has not seen it: it waits for it.
    fire();
    g.run(150, [&] { return g.c(1).dead(); });
    g[1].flags = kFlagAway;
    g.run(600);
    CHECK(static_cast<uint8_t>(life + 2) == g.c(1).life());
    g[1].flags = 0;
    g.run(400);
    CHECK(static_cast<uint8_t>(life + 3) == g.c(1).life());
    CHECK(g.finish().deaths == 3);
}

// What a mission is to whom: shown in its own world only, however late the word of it comes, and
// its jumps are those of the player whose game runs it, whoever hosts the session.
static void test_mission_of_its_world() {
    Party g(4);
    g.run(300);
    g.server->command("world p1 5"); g.server->command("world p3 5"); g.run(400);
    g.c(0).report_mission(MissionSt::Running, 0, false, "Job A", "go there"); g.c(1).report_mission(MissionSt::Running, 0, false, "Job B", ""); g.run(400);
    const auto name = [&](int i) { return g.c(i).mission().state == MissionSt::Running ? g.c(i).mission().name : std::string("-"); };
    CHECK(name(0) == "Job A" && name(1) == "Job B" && name(2) == "Job A" && name(3) == "Job B");
    // Everything but the reliable events arrives: the old world's mission is not shown in the new one.
    const auto lose_events = [&](int i, int ms, bool keep) {
        g[i].lose = [](const std::vector<uint8_t>& b) { return b.size() > 3 && b[3] == static_cast<uint8_t>(Msg::Reliable); };
        g[i].keep_lost = keep;
        g.run(ms);
        g[i].lose = {};
    };
    std::vector<std::string> told;
    g.c(2).set_mission_hook([&](const MissionView& m) { told.push_back(m.state == MissionSt::Running ? m.name : "-"); });
    g.server->command("world p2 5");
    lose_events(2, 700, false);
    CHECK(g.c(2).world() == 5 && name(2) == "-" && told == std::vector<std::string>{"-"});
    g.run(700);
    CHECK(name(2) == "Job B" && told == (std::vector<std::string>{"-", "Job B"}));
    // Events of the world it left that come once it is elsewhere: "Job B" is over and "Job C" begins
    // there, all of it held up until after the move.
    told.clear();
    g[2].lose = [](const std::vector<uint8_t>& b) { return b.size() > 3 && b[3] == static_cast<uint8_t>(Msg::Reliable); };
    g[2].keep_lost = true;
    g.c(1).report_mission(MissionSt::Passed, 0, false, "Job B", ""); g.run(150);
    g.c(3).report_mission(MissionSt::Running, 0, false, "Job C", ""); g.run(150);
    g.server->command("world p2 0"); g.run(300);
    CHECK(g.c(2).world() == 0 && name(2) == "-");
    g[2].lose = {};
    g[2].waiting.insert(g[2].waiting.begin(), g[2].lost.begin(), g[2].lost.end()); g[2].lost.clear();
    g.run(500);
    CHECK(name(2) == "Job A" && std::count(told.begin(), told.end(), "Job C") == 0);
    // The other way round: the events first, the snapshots that say the world after them.
    told.clear();
    g[2].lose = [](const std::vector<uint8_t>& b) { return b.size() > 3 && b[3] == static_cast<uint8_t>(Msg::Snapshot); };
    g[2].keep_lost = false;
    g.server->command("world p2 5"); g.run(300);
    CHECK(g.c(2).world() == 0 && name(2) == "Job A" && told.empty());
    g[2].lose = {}; g.run(300);
    CHECK(g.c(2).world() == 5 && name(2) == "Job C" && told == std::vector<std::string>{"Job C"});

    // The session's host is in world 0; player 3 runs world 5's mission, and players 1 and 2 are there.
    CHECK(g.c(0).host() && !g.c(3).host());
    std::vector<std::string> jumps[4];
    for (int i = 0; i < 4; ++i) g.c(i).set_var_hook([&jumps, i](const std::string& k, const std::string& v) { if (k == "ev.warp") jumps[i].push_back(v); });
    const auto jump = [&](int i, int x, int serial) { return std::to_string(x) + " 2 3 1 " + std::to_string(g.c(i).id()) + " " + std::to_string(serial); };
    const std::string good = jump(3, 10, g.c(3).mission().serial);
    g.c(3).set_var("ev.warp", good); g.run(300);
    CHECK(jumps[1] == std::vector<std::string>{good} && jumps[2] == std::vector<std::string>{good} && jumps[0].empty());
    g.c(1).set_var("ev.warp", jump(1, 11, g.c(1).mission().serial)); g.run(200);                 // in that world, but it is not its mission
    g.c(3).set_var("ev.warp", jump(3, 12, g.c(3).mission().serial + 1)); g.run(200);             // another mission's number
    g.c(3).set_var("time", "03:00"); g.run(200);                                                 // the clock stays the host's
    CHECK(jumps[0].empty() && jumps[1].size() == 1 && jumps[2].size() == 1 && !g.c(1).vars().count("time"));
    g.c(0).set_var("ev.warp", jump(0, 13, g.c(0).mission().serial)); g.run(200);                 // the host's, of its own mission: nobody else is there
    CHECK(jumps[0].size() == 1 && jumps[1].size() == 1);

    // And what the plugin makes of it.
    const uint16_t three = g.c(3).id(), two = g.c(2).id();
    const MissionView &m3 = g.c(3).mission(), &m2 = g.c(2).mission();
    CHECK(vmp::leads_mission(m3, three) && !vmp::leads_mission(m2, two) && !vmp::holds_story(m3, three) && vmp::holds_story(m2, two));
    CHECK(vmp::follows_mission(m2, two, three, m2.serial) && !vmp::follows_mission(m2, two, three, m2.serial + 1) && !vmp::follows_mission(m2, two, g.c(0).id(), m2.serial) &&
          !vmp::follows_mission(m3, three, three, m3.serial));
    g.c(3).report_mission(MissionSt::Over, 0, false, "Job C", ""); g.run(300);
    CHECK(!vmp::leads_mission(g.c(3).mission(), three) && !vmp::holds_story(g.c(2).mission(), two) && !vmp::follows_mission(g.c(2).mission(), two, three, m2.serial));
}

// vicemp.ini as the plugin reads it, and a password that is the same at both ends.
static void test_settings_file() {
    const auto value = [](std::string_view text, const char* key) {
        std::string out = "(none)";
        for (const auto& [k, v] : vmp::ini_pairs(text)) if (k == key) out = v;
        return out;
    };
    CHECK(value("\xEF\xBB\xBF# a note\r\n enabled = 1 \r\nserver=a.b:1\r\npassword=a=b #c\r\nname=x", "enabled") == "1");
    CHECK(value("password=a=b #c\r\nname=x", "password") == "a=b #c" && value("password=a\nname=x", "name") == "x" && value("password=\n", "password").empty());
    std::vector<std::string> good = {"x", "two words", "#hash", "a=b", "\xD7\xA9\xD7\x9C\xD7\x95\xD7\x9D", std::string(kMaxPassword, 'p')};
    for (const std::string& w : good) CHECK(valid_password(w) && value("enabled=1\npassword=" + w + "\nserver_key=\n", "password") == w && value("enabled=1\r\npassword=" + w + "\r\n", "password") == w);
    for (const std::string& w : {std::string("seven77 "), std::string(" x"), std::string("x\t"), std::string("a\nb"), std::string("a\x1a" "b"), std::string(300, 'p'), std::string(kMaxPassword + 1, 'p')}) CHECK(!valid_password(w));
    CHECK(valid_password("") && value("password=" + std::string(5000, 'q') + "\nname=z", "password").size() == 5000 && value("password=" + std::string(5000, 'q') + "\nname=z", "name") == "z");
}

// Every address the server's name gives gets its turn, and a session that runs is left alone.
static void test_server_addresses() {
    using vmp::Address;
    const auto at = [](uint8_t n, bool v6) { Address a; a.raw[0] = n; a.len = v6 ? 28 : 16; a.v6 = v6; return a; };
    const Address six = at(1, true), six2 = at(2, true), four = at(3, false), four2 = at(4, false);
    constexpr uint64_t s = 1'000'000;
    vmp::Addresses a;
    CHECK(!a.now() && !a.turn(false, 0, 9 * s));
    a.offer({six, six2, six, four}); a.begin(10 * s);
    CHECK(a.count() == 3 && *a.now() == six);
    CHECK(!a.turn(false, 0, 13 * s) && a.turn(false, 0, 14 * s) && *a.now() == four); // the other kind next, not the next IPv6 one
    CHECK(!a.turn(false, 0, 15 * s) && a.turn(false, 0, 18 * s) && *a.now() == six2 && a.turn(false, 0, 22 * s) && *a.now() == six && a.turn(false, 0, 26 * s) && *a.now() == four);
    for (uint64_t t = 27; t < 100; ++t) CHECK(!a.turn(true, t * s, t * s)); // connected: it stays
    a.offer({six2, four2, four, six}); // the same ones in another order, and one more
    CHECK(*a.now() == four && !a.turn(true, 100 * s, 100 * s));
    a.offer({four2}); // the name moved, but the one in use still answers
    CHECK(*a.now() == four && !a.turn(true, 100 * s, 101 * s) && a.turn(true, 100 * s, 103 * s) && *a.now() == four2);
    CHECK(!a.turn(false, 0, 200 * s)); // one address: nowhere else to go
    a.offer({}); // a lookup that failed
    CHECK(*a.now() == four2);
    a.offer({six}); // not connected: at once
    CHECK(a.turn(false, 0, 201 * s) && *a.now() == six);
    std::vector<Address> many;
    for (uint8_t i = 10; i < 40; ++i) many.push_back(at(i, i & 1));
    vmp::Addresses b;
    b.offer(many);
    CHECK(b.count() == 8);
}

// What a player's game signals (its mission's jump) is of the world it was said in, and of that player.
static void test_signal_of_its_world() {
    for (int order = 0; order < 3; ++order) {
        Party g(2, [](ServerConfig& c) { c.max_players = 4; });
        g.run(300);
        const int host = g.c(0).host() ? 0 : 1, guest = 1 - host;
        int heard = 0;
        g.c(guest).set_var_hook([&](const std::string& k, const std::string&) { heard += k == "ev.warp"; });
        g.c(host).report_mission(MissionSt::Running, 0, false, "Trip", ""); g.run(200);
        const std::string trip = " " + std::to_string(g.c(host).id()) + " " + std::to_string(g.c(host).mission().serial);
        const std::string jump = "1 2 3 1" + trip;
        g.c(host).set_var("ev.warp", jump);
        g.run(200);
        CHECK(heard == 1 && g.c(guest).vars().count("ev.warp"));
        heard = 0;
        g[guest].held = true;
        g.c(host).set_var("ev.warp", "4 5 6 2" + trip);
        g.run(200);
        if (order < 2) g.server->command("world p" + std::to_string(guest) + " 1");
        else g.c(host).disconnect(); // gone before the guest hears of either
        g.run(300);
        if (order == 1) std::reverse(g[guest].waiting.begin(), g[guest].waiting.end()); // the newest first: the jump reaches it in the other world
        g[guest].held = false;
        g.run(300);
        CHECK((order < 2) == (g.c(guest).world() == 1));
        // (The very first of those packets may be the jump, sent again: then it is heard, before anything can have said that the world is another.)
        CHECK(order != 1 || heard <= 1);
        CHECK(!g.c(guest).vars().count("ev.warp")); // what a game acts on, a frame later, is not there any more
        if (order == 2) continue;
        // In the same world again it hears the next one, and none of the old.
        heard = 0;
        g.server->command("world p" + std::to_string(guest) + " 0");
        g.run(400);
        CHECK(heard == 0);
        g.c(host).set_var("ev.warp", "7 8 9 3" + trip);
        g.run(200);
        CHECK(heard == 1);
    }
}

// No seat is given out that the car does not have, by the rider's own game's count.
static void test_seats_of_the_car() {
    Party g(1, [](ServerConfig& c) { c.max_players = 8; });
    g[0].flags = kFlagVehicle; g[0].meta.model = 1; g[0].meta.model2 = 0x777;
    g.run(300);
    const uint16_t car = g.c(0).my_car();
    std::vector<int> told(6, -1);
    for (int i = 1; i <= 5; ++i) {
        auto& x = g.add("r" + std::to_string(i), {1, 0, 0});
        x.flags = kFlagVehicle; x.meta.model = 2; x.meta.model2 = 0x777; x.meta.car = car; x.meta.seat = 1; x.meta.room = 3; // four doors
        x.core->set_seat_hook([&told, i](uint16_t, uint8_t s) { told[static_cast<size_t>(i)] = s; });
        g.run(120);
    }
    g.run(300);
    CHECK(told[1] == -1 && told[2] == 2 && told[3] == 3 && told[4] == 0 && told[5] == 0);
    std::multiset<int> seats;
    for (int i = 1; i <= 5; ++i) if (const Replica* r = g.seen(0, i); r && r->meta.car == car) { seats.insert(r->meta.seat); CHECK(r->meta.room == 0); }
    CHECK(seats == std::multiset<int>({1, 2, 3}));
    g[5].meta.seat = 7; // a seat there is none of, even free
    g[3].flags = 0; g[3].meta.model2 = 0; g[3].meta.car = kNoLink; g[3].meta.seat = g[3].meta.room = 0;
    g.run(300);
    const Replica* r = g.seen(0, 5);
    const Replica* r4 = g.seen(0, 4);
    CHECK(r && r4 && (r->meta.car == car) != (r4->meta.car == car) && std::max(r->meta.car == car ? r->meta.seat : 0, r4->meta.car == car ? r4->meta.seat : 0) == 3); // one of the two gets the free one
}

// Harm that finds its owner's queue full waits for room: that game's ped would live on otherwise.
static void test_harm_waits_for_room() {
    Party g(8, [](ServerConfig& c) { c.max_players = 8; c.hit_damage = 0; });
    int owner = 0;
    for (int i = 0; i < 8; ++i) if (g.c(i).authority()) owner = i;
    for (int i = 0; i < 8; ++i) g[i].pos = {static_cast<float>(i % 3), static_cast<float>(i / 3), 0};
    constexpr int kPeds = 30;
    for (int k = 0; k < kPeds; ++k) {
        OwnedEntity e;
        e.k = static_cast<uint8_t>(k); e.kind = Kind::Ped; e.model = 0x50; e.pos = {1, 1, 0};
        e.has_detail = true; e.look.known = kLookHealth; e.look.health = 10000;
        g[owner].list.push_back(e);
    }
    g.run(900);
    const int other = owner ? 0 : 1;
    std::vector<uint16_t> peds(kPeds, kNoLink);
    for (uint16_t id : g.c(other).live()) if (is_entity(id)) peds[g.c(other).replicas()[id].meta.k] = id;
    CHECK(std::count(peds.begin(), peds.end(), kNoLink) == 0);
    std::map<int, int> left; // k -> the health it was last told is left
    g.c(owner).set_harm_hook([&](int k, uint8_t, uint16_t, int, int hp) { left[k] = hp; });
    g[owner].held = true; // it hears nothing and acks nothing, for longer than its combat lane has room
    for (int i = 0; i < 70; ++i) {
        for (int who = 0; who < 8; ++who) if (who != owner) for (int n = 0; n < 4; ++n) g.c(who).harm(peds[static_cast<size_t>((i * 4 + n + who * 4) % kPeds)], 1, false, Cause::Melee);
        g.run(90);
    }
    g.run(700);
    g.c(other).harm(peds[0], 200, true, Cause::Melee); // the last of it: one is killed
    g.run(700);
    CHECK(left.empty());
    g[owner].held = false;
    const auto told_all = [&] { // it is told what everyone else sees
        for (int k = 0; k < kPeds; ++k) {
            const Replica& r = g.c(other).replicas()[peds[static_cast<size_t>(k)]];
            if (!left.count(k) || left[k] != r.meta.look.health) return false;
        }
        return true;
    };
    g.run(9000, told_all);
    CHECK(told_all() && left[0] == 0);
    CHECK(g.finish().harm_held > 0);
}

// How a ped walks: its own game's word, or its speed, without wavering between two.
static void test_gait() {
    CHECK(vmp::gait(0, 2, 2) == 0 && vmp::gait(0.1f, 1, 0) == 0 && vmp::gait(1.7f, 0, 0) == 1 && vmp::gait(5.5f, 0, 0) == 2 && vmp::gait(6.5f, 0, 0) == 3);
    CHECK(vmp::gait(5.5f, 1, 1) == 1 && vmp::gait(1.7f, 0, 3) == 3); // as it is said
    CHECK(vmp::gait(2.6f, 1, 0) == 1 && vmp::gait(2.6f, 2, 0) == 2 && vmp::gait(5.8f, 2, 0) == 2 && vmp::gait(5.8f, 3, 0) == 3);
    CHECK(vmp::gait(std::nanf(""), 1, 0) == 0);
}

// A wall between two players is known to the games of others near them: they are asked.
static void test_walls() {
    const auto wall = [](const LookMsg&) { return Sight::Wall; };
    const auto open = [](const LookMsg&) { return Sight::Open; };
    const auto unknown = [](const LookMsg&) { return Sight::Unknown; };
    {
        Party g(5, [](ServerConfig& c) { c.regen_per_s = 0; });
        for (int i = 0; i < 5; ++i) g[i].has_game(wall);
        g[0].pos = {0, 0, 0}; g[1].pos = {10, 0, 0};
        for (int i = 2; i < 5; ++i) g[i].pos = {5, static_cast<float>(i) * 3, 0};
        g.run(400);
        LookMsg last;
        g[2].eyes = [&](const LookMsg& m) { last = m; return Sight::Wall; };
        const auto shoot = [&](int ms = 250) { const int had = g.c(1).health(); g.c(0).send_fire(now_us(), g[0].pos, {1, 0, 0}, 300); g.run(ms); return had - g.c(1).health(); };
        CHECK(shoot() == 0 && g[2].looked == 1 && g[3].looked == 1 && g[4].looked == 1); // all say: a wall
        CHECK(g[0].looked == 0 && g[1].looked == 0); // those with a side are not asked
        CHECK(!last.body && near_to(last.from, {0, 0, 0}) && last.to.x > 9.55f && last.to.x < 9.8f);
        g[3].eyes = open;
        CHECK(shoot() == 0); // two against one
        g[4].eyes = open;
        CHECK(shoot() == 20);
        g[3].eyes = unknown; g[4].eyes = unknown; // their map is not loaded there: the one who knows decides
        CHECK(shoot() == 0);
        g[2].eyes = unknown;
        CHECK(shoot() == 20);
        g[2].eyes = wall; g[3].eyes = wall; g[4].eyes = wall;
        for (int i = 2; i < 5; ++i) g[i].looked = 0;
        for (int i = 2; i < 5; ++i) { // the first thing said after it was asked is lost, and the answer with it
            ClientCore& c = g.c(i);
            g[i].eyes = [&c](const LookMsg&) { c.lose_next(3); return Sight::Wall; };
        }
        CHECK(shoot(400) == 0 && g[2].looked == 1 && g[3].looked == 1 && g[4].looked == 1); // asked again, it says the same without looking twice
        for (int i = 2; i < 5; ++i) g[i].eyes = {};
        CHECK(shoot(60) == 0 && shoot(600) == 40); // no answer: after a moment the shooter is believed (the first shot's too)
        for (int i = 2; i < 5; ++i) { g[i].pos = {5, 500, 0}; g[i].flags = kFlagTeleport; }
        g.run(100);
        for (int i = 2; i < 5; ++i) g[i].flags = 0;
        for (int i = 2; i < 5; ++i) { g[i].looked = 0; g[i].eyes = wall; }
        g.run(300);
        CHECK(shoot() == 20 && g[2].looked == 0); // nobody near enough to know
        const ServerStats& st = g.finish();
        CHECK(st.walls_asked == 8 && st.walls_stopped == 4 && st.walls_unseen == 3 && st.hits == 5);
    }
    { // a blast: with nobody else there, the thrower's own game is asked
        Party g(2, [](ServerConfig& c) { c.regen_per_s = 0; });
        g[0].has_game(wall); g[1].has_game(open);
        g[0].pos = {0, 0, 0}; g[1].pos = {10, 0, 0};
        g.run(400);
        const auto blast = [&](uint8_t pid) {
            const int had = g.c(1).health();
            g.c(0).send_projectile(pid, ShotKind::Flying, 0, 0x77, {7, 0, 0}, {1, 0, 0}); g.run(100);
            g.c(0).send_projectile(pid, ShotKind::Exploded, 0, 0x77, {9, 0, 0}, {}); g.run(500);
            return had - g.c(1).health();
        };
        bool body = false;
        g[0].eyes = [&](const LookMsg& m) { body = m.body; return Sight::Wall; };
        CHECK(blast(1) == 0 && body && g[0].looked == 1 && g[1].looked == 0);
        g[0].eyes = open;
        CHECK(blast(2) > 30);
    }
    { // a server that does not ask
        Party g(3, [](ServerConfig& c) { c.walls = false; });
        g[0].pos = {0, 0, 0}; g[1].pos = {10, 0, 0}; g[2].pos = {5, 5, 0};
        g[2].has_game(wall);
        g.run(400);
        g.c(0).send_fire(now_us(), g[0].pos, {1, 0, 0}, 300);
        g.run(250);
        CHECK(g.c(1).health() == 80 && g[2].looked == 0);
    }
    LookMsg m{7, {1, 2, 3}, {4, 5, 6}, true}, mb;
    uint8_t b[64];
    size_t n = encode(m, b, sizeof b);
    Reader r(b, n); Msg t{};
    CHECK(parse_header(r, t) && t == Msg::Look && decode(mb, r) && mb.id == 7 && mb.body && near_to(mb.from, m.from) && near_to(mb.to, m.to));
    m.to.x = 1e9f; n = encode(m, b, sizeof b);
    Reader far(b, n);
    CHECK(parse_header(far, t) && !decode(mb, far));
}

// What the review of protocol 15 found, each as it was shown to go wrong.
static int cars_standing(const ClientCore& c) {
    int n = 0;
    for (uint16_t id : c.live()) if (is_entity(id) && c.replicas()[id].has_meta && c.replicas()[id].meta.kind == Kind::Vehicle) ++n;
    return n;
}
static OwnedEntity listed(int k, Kind kind, uint64_t model, Vec3 pos) {
    OwnedEntity o;
    o.k = static_cast<uint8_t>(k); o.gen = 1; o.kind = kind; o.model = model; o.pos = pos;
    return o;
}
static void test_review15() {
    auto relog = [](Party& g, int i) { // the same game, a new session from the same socket
        auto& x = g[i];
        ClientConfig cc;
        cc.name = "p" + std::to_string(i);
        x.core = std::make_unique<ClientCore>(cc, now_us(), [&x, a = g.sa](const uint8_t* d, size_t k) { x.sock.send(d, k, a); });
    };
    auto drives = [](Party::Player& x, uint64_t model) { x.flags = kFlagVehicle; x.meta.model = 1; x.meta.model2 = model; };
    { // a new session of the same game does not leave a second copy of its car behind
        Party g(2);
        drives(g[0], 0x99); g[0].pos = {5, 5, 0};
        g.run(400);
        const uint16_t first = g.c(0).my_car();
        CHECK(is_entity(first));
        relog(g, 0);
        g.run(700);
        CHECK(g.c(0).my_car() == first && cars_standing(g.c(1)) == 0); // at its wheel
        g[0].flags = 0; g[0].meta.model2 = 0; g[0].pos = {7, 5, 0}; g[0].list = {listed(kParkedK, Kind::Vehicle, 0x99, {5, 5, 0})};
        g.run(400);
        CHECK(cars_standing(g.c(1)) == 1);
        for (int k = 0; k < 2; ++k) { relog(g, 0); g.run(600); CHECK(cars_standing(g.c(1)) == 1); } // parked
    }
    { // who came back to life and leaves whole is not dead when it returns
        Party g(2, [](ServerConfig& c) { c.respawn_ms = 700; c.walls = false; c.hit_damage = 100; });
        g[1].pos = {20, 0, 0};
        g.run(300);
        g.c(0).send_fire(now_us(), g[0].pos, {1, 0, 0}, 100);
        g.run(400, [&] { return g.c(1).dead(); });
        CHECK(g.c(1).dead());
        g.c(1).disconnect(); g.run(50); relog(g, 1); g.run(400, [&] { return g.c(1).dead(); });
        CHECK(g.c(1).dead()); // leaving does not heal
        g[1].flags = kFlagDead; g.run(200); g[1].flags = 0; g.run(1500, [&] { return !g.c(1).dead(); });
        CHECK(!g.c(1).dead());
        g.c(1).disconnect(); g.run(50); relog(g, 1); g.run(500);
        CHECK(g.c(1).connected() && !g.c(1).dead() && g.c(1).health() == 100);
    }
    { // a car of the host's mission: a guest rides in it, and can take its wheel
        Party g(2);
        const int host = g.c(0).authority() ? 0 : 1, guest = 1 - host;
        g[host].list = {listed(kMissionK0 + 1, Kind::Vehicle, 0x77, {4, 0, 0})};
        g[guest].pos = {4, 1, 0};
        g.run(500);
        const uint16_t car = g.c(guest).find_owned(g.c(host).id(), kMissionK0 + 1);
        CHECK(is_entity(car));
        drives(g[guest], 0x77); g[guest].meta.car = car; g[guest].meta.seat = 1; g[guest].meta.room = 3;
        g.run(300);
        const Replica* r = g.seen(host, guest);
        CHECK(r && r->meta.car == car && r->meta.seat == 1);
        int given = -1;
        g.c(host).set_given_hook([&](int k, uint8_t, uint16_t id, uint16_t) { if (id == car) given = k; });
        g[guest].meta.seat = 0;
        g.run(400);
        r = g.seen(host, guest);
        CHECK(g.c(guest).my_car() == car && r && r->meta.car == car && given == kMissionK0 + 1);
        g.run(300); // the host's game goes on listing it for a moment: not heard
        CHECK(cars_standing(g.c(guest)) == 0);
    }
    { // a shot from past the wall, by someone who stands still and says it is fast
        const auto wall = [](const LookMsg& m) { return (m.from.x < 10) != (m.to.x < 10) ? Sight::Wall : Sight::Open; };
        Party g(4, [](ServerConfig& c) { c.regen_per_s = 0; });
        for (int i = 0; i < 4; ++i) g[i].has_game(wall);
        g[0].pos = {0, 0, 0}; g[1].pos = {30, 0, 0}; g[2].pos = {15, 6, 0}; g[3].pos = {15, 9, 0};
        g.run(400);
        g[0].said = false;
        for (int s = 0; s < 3; ++s) {
            for (int k = 0; k < 10; ++k) { g.c(0).send_state(now_us(), g[0].pos, {170, 0, 0}, 0, 0, g[0].meta, {}); g.run(10); }
            g.c(0).send_fire(now_us(), {s ? 25.0f : 4.0f, 0, 0}, {1, 0, 0}, 300);
        }
        g.run(500);
        CHECK(g.c(1).health() == 100);
        CHECK(g.finish().violations >= 2);
    }
    { // another world and back: what is done to a ped goes on being counted, and its health is known at once
        Party g(2, [](ServerConfig& c) { c.hit_damage = 0; });
        const int owner = g.c(0).authority() ? 0 : 1, other = 1 - owner;
        OwnedEntity e = listed(kMissionK0 + 1, Kind::Ped, 0x50, {1, 1, 0});
        e.has_detail = true; e.look.known = kLookHealth; e.look.health = 1000;
        g[owner].list = {e};
        g.run(600);
        auto ped = [&] { return g.c(other).find_owned(g.c(owner).id(), kMissionK0 + 1); };
        auto hp = [&] { const Replica* r = shown(g.c(other), ped()); return r ? static_cast<int>(r->meta.look.health) : -1; };
        CHECK(hp() == 1000);
        g.c(other).harm(ped(), 300, false, Cause::Melee);
        g.run(700);
        CHECK(hp() == 700);
        const std::string who = "world p" + std::to_string(other);
        g.server->command(who + " 5"); g.run(500);
        g.server->command(who + " 0"); g.run(700);
        CHECK(hp() == 700);
        g.c(other).harm(ped(), 100, false, Cause::Melee);
        g.run(700);
        CHECK(hp() == 600);
    }
    { // a frame of a second leaves a heap of packets: their waiting is not the connection's
        Party g(2);
        g.run(1200);
        const int64_t before = static_cast<int64_t>(g.c(1).server_time(1'000'000'000));
        g[1].held = true; g.run(1000); g[1].held = false; g.run(60);
        const int64_t after = static_cast<int64_t>(g.c(1).server_time(1'000'000'000));
        CHECK(std::llabs(after - before) < 15'000);
    }
}

// Someone on foot whose game runs at 20 uneven frames a second, and whose speed is worked out
// from them: drawn ahead of its newest sample the picture shakes; drawn a moment late
// (walk_late) it moves evenly, on its way, and stops where it stopped.
static void test_walk_late() {
    Party t(1, [](ServerConfig& sc) { sc.walls = false; });
    ClientConfig cc;
    cc.name = "late"; cc.walk_late = true;
    t.add("late", {3, 0, 0}, &cc);
    t.add("ahead", {6, 0, 0});
    t.run(800);
    CHECK(t.seen(1, 0) && t.seen(2, 0));
    std::mt19937 rng(7);
    auto way = [](float s) { return Vec3{1.6f * s, 2.0f * std::sin(s * 0.4f), 0.15f * std::sin(s)}; }; // where it is after `s` seconds
    t[0].said = false;
    const uint64_t t0 = now_us();
    uint64_t next = t0, was_us = t0;
    Vec3 was = way(0), vel;
    struct Seen { uint64_t t; Vec3 at; };
    std::vector<Seen> shown_at[2];
    uint64_t look_us = t0;
    double late_sum = 0, off_worst = 0; int late_n = 0;
    while (now_us() - t0 < 6'000'000) {
        const uint64_t now = now_us();
        if (now >= next) { // one frame of its game: the place is that of the frame's start, the time when the plugin gets to it
            const float s = static_cast<float>(now - t0) * 1e-6f;
            const Vec3 at = way(s);
            const uint64_t took = std::max<uint64_t>(now - was_us, 5000);
            vel = vel + ((at - was) * (1e6f / static_cast<float>(took)) * (0.6f + 0.8f * static_cast<float>(rng() % 100) * 0.01f) - vel) * 0.5f;
            was = at; was_us = now;
            t.c(0).send_state(now, at, vel, 0, 0, {}, {});
            next = now + 30'000 + rng() % 40'000;
        }
        t.run(1);
        if (now >= look_us) {
            look_us += 16'667;
            for (int k = 0; k < 2; ++k) if (const Replica* r = t.seen(k + 1, 0)) {
                const Vec3 p = t.c(k + 1).render_pos(*r, now);
                if (now - t0 > 1'500'000) shown_at[k].push_back({now, p});
                if (!k && now - t0 > 1'500'000) {
                    const float late = t.c(1).late_by(*r, now);
                    late_sum += late; late_n++;
                    off_worst = std::max(off_worst, static_cast<double>((p - way(static_cast<float>(now - t0) * 1e-6f - late)).length()));
                }
            }
        }
    }
    // How unevenly it moves: the speed from one picture to the next against the mean over eleven.
    auto uneven = [](const std::vector<Seen>& v) {
        double sum = 0; int n = 0;
        for (size_t i = 6; i + 6 < v.size(); ++i) {
            auto speed = [&](size_t a, size_t b) { return static_cast<double>((v[b].at - v[a].at).length()) / (static_cast<double>(v[b].t - v[a].t) * 1e-6); };
            const double d = speed(i - 1, i) - speed(i - 6, i + 5);
            sum += d * d; ++n;
        }
        return n ? std::sqrt(sum / n) : 99.0;
    };
    const double late = uneven(shown_at[0]), ahead = uneven(shown_at[1]);
    std::printf("note: a walker at 1.6 m/s is drawn with its speed off by %.2f m/s (drawn ahead: %.2f), %.0f ms late, %.2f m off its way at worst\n", late, ahead, late_n ? late_sum / late_n * 1000 : 0, off_worst);
    CHECK(shown_at[0].size() > 100 && late < 0.35 && late < ahead * 0.5);
    CHECK(late_n && late_sum / late_n < 0.25 && off_worst < 0.25);
    // It stops: drawn there soon after, and it stays.
    const Vec3 end = was;
    for (int i = 0; i < 12; ++i) { t.c(0).send_state(now_us(), end, {}, 0, 0, {}, {}); t.run(50); }
    const Replica* r = t.seen(1, 0);
    CHECK(r && near_to(t.c(1).render_pos(*r, now_us()), end, 0.05f) && t.c(1).render_vel(*r, now_us()).length() < 0.1f);
    // A jump is not walked: it is there at once.
    t.c(0).send_state(now_us(), end + Vec3{100, 0, 0}, {}, 0, kFlagTeleport, {}, {});
    t.run(100);
    r = t.seen(1, 0);
    CHECK(r && near_to(t.c(1).render_pos(*r, now_us()), end + Vec3{100, 0, 0}, 0.05f));
    // A shot at what is drawn hits, though it is drawn late: it runs past at 6 m/s, and the
    // shooter stands 20 m to the side.
    const Vec3 from = end + Vec3{100, 0, 0};
    t[1].pos = from + Vec3{6, -20, 0};
    t[1].flags = kFlagTeleport; t.run(60); t[1].flags = 0; t.run(1200);
    const uint64_t run0 = now_us();
    bool fired = false;
    for (uint64_t now = run0; now - run0 < 1'800'000; now = now_us()) {
        const float s = static_cast<float>(now - run0) * 1e-6f;
        t.c(0).send_state(now, from + Vec3{6 * s, 0, 0}, {6, 0, 0}, 0, 0, {}, {});
        t.run(15);
        r = t.seen(1, 0);
        if (!fired && s > 1.2f && r) {
            const uint64_t at = now_us();
            const Vec3 o = t[1].pos, d = t.c(1).render_pos(*r, at) - o;
            t.c(1).send_fire(at, o, d * (1.0f / d.length()), 0, 0);
            CHECK(t.c(1).late_by(*r, at) * 6.0f > 0.4f); // judged by now it would miss
            fired = true;
        }
    }
    CHECK(t.finish().hits == 1);
}

// What the review of protocol 16 found.
static void test_review16() {
    const auto wall_at = [](float x) { return [x](const LookMsg& m) { return (m.from.x < x) != (m.to.x < x) ? Sight::Wall : Sight::Open; }; };
    { // a wall just in front of the body: 9.52 m away, the one behind it at 10
        Party g(3, [](ServerConfig& c) { c.regen_per_s = 0; c.max_client_kbps = 70; }); // (a line with room for one question a tick)
        for (int i = 0; i < 3; ++i) g[i].has_game(wall_at(9.52f));
        g[0].pos = {0, 0, 0}; g[1].pos = {10, 0, 0}; g[2].pos = {5, 6, 0};
        g.run(400);
        const auto shoot = [&](float reach, bool wall) { const int had = g.c(1).health(); g.c(0).send_fire(now_us(), g[0].pos, {1, 0, 0}, reach, 0, wall); g.run(300); return had - g.c(1).health(); };
        CHECK(shoot(9.52f, true) == 0 && g[2].looked == 0); // the shooter's own game says so: nobody is asked
        CHECK(shoot(9.52f, false) == 0 && g[2].looked == 1); // it does not say what it was: the witness sees it
        CHECK(shoot(300, false) == 0 && g[2].looked == 2);   // it claims a clear line
        g[2].eyes = wall_at(10.3f);
        CHECK(shoot(10.3f, true) == 20); // the wall it leans on is behind it
        CHECK(shoot(9.7f, true) == 0);   // one it leans on from the other side is not
        const ServerStats& st = g.finish();
        CHECK(st.walls_asked == 3 && st.walls_stopped == 2 && st.looks_sent >= 3 && st.wall_us.size() == 3);
    }
    { // a verdict is of one world: the shooter is taken to another one meanwhile, then the witness is
        Party g(3, [](ServerConfig& c) { c.regen_per_s = 0; });
        g[0].has_game({}); g[1].has_game({}); g[2].has_game({}); // asked, the witness says nothing
        g[0].pos = {0, 0, 0}; g[1].pos = {10, 0, 0}; g[2].pos = {5, 6, 0};
        g.run(400);
        g.c(0).send_fire(now_us(), g[0].pos, {1, 0, 0}, 300); g.run(40);
        g.server->command("world p0 5"); g.run(600);
        CHECK(g.c(1).health() == 100);
        g.server->command("world p0 0"); g.run(600);
        g.c(0).send_fire(now_us(), g[0].pos, {1, 0, 0}, 300); g.run(40);
        g.server->command("world p2 5"); g.run(400, [&] { return g.c(2).world() == 5; });
        CHECK(g.c(2).world() == 5);
        g[2].eyes = [](const LookMsg&) { return Sight::Wall; }; // it would look in the world it is in now
        g.run(500);
        CHECK(g[2].looked == 0 && g.c(1).health() == 80);
        CHECK(g.finish().walls_moved == 1);
    }
    { // a game that shares no street is not put in charge of one
        Party g(2);
        Ready q;
        q.kind = ClientKind::Game; q.build = 1; q.can = kAbleAll; q.on = kAbleAll & ~kAbleStreet;
        const int first = g.c(0).id() < g.c(1).id() ? 0 : 1, second = 1 - first;
        g.c(first).report_ready(q);
        g[second].has_game({});
        g.run(700);
        CHECK(!g.c(first).authority() && g.c(second).authority());
        q.on = kAbleAll; q.lost = kAbleStreet;
        g.c(second).report_ready(q);
        g.run(700);
        CHECK(!g.c(first).authority() && !g.c(second).authority());
        q.lost = 0;
        g.c(first).report_ready(q);
        g.run(700);
        CHECK(g.c(first).authority());
    }
    { // a game is brought back to life when its player has died there, not before; a bot after a moment
        Party g(3, [](ServerConfig& c) { c.respawn_ms = 300; c.walls = false; c.hit_damage = 100; });
        Ready bot;
        bot.kind = ClientKind::Headless;
        g[1].has_game({}); g.c(2).report_ready(bot);
        g[0].pos = {0, 0, 0}; g[1].pos = {10, 0, 0}; g[2].pos = {0, 10, 0};
        g.run(400);
        g.c(0).send_fire(now_us(), g[0].pos, {1, 0, 0}, 100); g.run(100);
        g.c(0).send_fire(now_us(), g[0].pos, {0, 1, 0}, 100); g.run(100);
        CHECK(g.c(1).dead() && g.c(2).dead());
        g.run(1500);
        CHECK(g.c(1).dead() && !g.c(2).dead());
        g[1].flags = kFlagDead; g.run(200);
        CHECK(g.c(1).dead());
        g[1].flags = 0; g.run(300);
        CHECK(!g.c(1).dead() && g.c(1).health() == 100);
    }
    { // what lies still goes on being shown, also when who left it there is far away, and goes off there
        Party g(2, [](ServerConfig& c) { c.walls = false; });
        g[1].pos = {12, 0, 0};
        g.run(300);
        const auto at = [&](ShotKind k) { g.c(0).send_projectile(7, k, 0, 0x77, {9, 0, 0}, {}); };
        at(ShotKind::Flying); g.run(100);
        g[0].pos = {400, 0, 0}; g[0].flags = kFlagTeleport; g.run(60); g[0].flags = 0; g.run(200);
        const int had = g.ends(1, ShotKind::Flying);
        at(ShotKind::Flying); g.run(150);
        CHECK(had == 1 && g.ends(1, ShotKind::Flying) == 2);
        at(ShotKind::Exploded); g.run(400);
        CHECK(g.ends(1, ShotKind::Exploded) == 1 && g.c(1).health() < 100 && g.finish().violations == 0);
    }
}

// Drawn a moment late or not, each is judged where it was drawn: someone who runs, behind
// someone who drives across the line of fire; and over a connection that is slow one way.
static void test_mixed_targets() {
    for (const uint64_t up_us : {uint64_t{0}, uint64_t{255'000}}) {
        Party t(1, [](ServerConfig& sc) { sc.walls = false; sc.regen_per_s = 0; });
        ClientConfig cc;
        cc.name = "late"; cc.walk_late = true;
        t.add("late", {0, -20, 0}, &cc);
        t.add("car", {0, -8, 0});
        t[2].flags = kFlagVehicle; t[2].meta.model2 = 0x99;
        t.run(1000);
        // Both go along x: the one on foot at 6 m/s, 20 m off, the car at 15 m/s, 12 m off. The line
        // goes through the runner as drawn; a fifth of a second before, the car stood on it.
        const uint64_t t0 = now_us();
        t[0].said = t[2].said = false;
        int fired = 0;
        uint64_t at = 0;
        Vec3 o, d;
        const auto car_x = [](float s) { return 15.0f * (s - 1.2f); };
        for (uint64_t now = t0; now - t0 < 2'600'000; now = now_us()) {
            const float s = static_cast<float>(now - t0) * 1e-6f;
            t.c(0).send_state(now, {6 * (s - 1.4f), 0, 0}, {6, 0, 0}, 0, 0, {}, {});
            t.c(2).send_state(now, {car_x(s), -8, 0}, {15, 0, 0}, 0, kFlagVehicle, t[2].meta, {});
            t.run(12);
            now = now_us();
            const Replica *man = t.seen(1, 0), *car = t.seen(1, 2);
            if (!at && man && car && s > 0.8f) {
                const Vec3 m = t.c(1).render_pos(*man, now), c = t.c(1).render_pos(*car, now);
                o = t[1].pos; d = (m - o) * (1.0f / (m - o).length());
                const float off = c.x - (o.x + d.x * (c.y - o.y) / d.y); // the car has gone past the line, 1 to 3 m
                if (off > 1.0f && off < 3.0f) { at = now; CHECK(t.c(1).late_by(*man, now) > 0.1f && t.c(1).late_by(*car, now) == 0); }
            }
            if (at && !fired && now - at >= up_us) { t.c(1).send_fire(at, o, d, 0, 0); fired = 1; } // (as it would come in, had it been that long on its way)
        }
        CHECK(fired && t.c(0).health() == 80 && t.c(2).health() == 100);
        CHECK(t.finish().hits == 1);
    }
}

// What the review of protocol 17 found.
static void test_review17() {
    { // a shot is judged by how its target stood when it was fired, not when it arrives
        Party g(2, [](ServerConfig& c) { c.regen_per_s = 0; c.walls = false; });
        g[0].pos = {0, 0, 0}; g[1].pos = {20, 0, 0};
        const auto shot_before = [&](uint8_t ped, uint8_t flags, float height) { // fired, then the target changes, then the shot arrives
            g[1].detail.ped = 0; g[1].flags = 0; g[1].meta.model2 = 0; g.run(400);
            const int had = g.c(1).health();
            const uint64_t at = now_us();
            g.run(20);
            g[1].detail.ped = ped; g[1].flags = flags; if (flags) g[1].meta.model2 = 0x99;
            g.run(150);
            g.c(0).send_fire(at, {0, 0, height}, {1, 0, 0});
            g.run(120);
            const int lost = had - g.c(1).health();
            g.c(0).send_fire(now_us(), {0, 0, height}, {1, 0, 0}); // and one at what it is now
            g.run(120);
            return std::make_pair(lost, had - lost - g.c(1).health());
        };
        CHECK(shot_before(kPedRagdoll, 0, 0.3f) == std::make_pair(20, 0));
        CHECK(shot_before(kPedCover, 0, 0.6f) == std::make_pair(20, 0));
        CHECK(shot_before(0, kFlagVehicle, -0.87f) == std::make_pair(20, 0));
    }
    { // a thing too fast to be heard of near the hand, and one whose flight is lost whole
        Party g(2, [](ServerConfig& c) { c.regen_per_s = 0; c.walls = false; });
        g[0].pos = {0, 0, 0}; g[1].pos = {50, 0, 0};
        g.run(400);
        g.c(0).launch_projectile(1, {1, 0, 0}); g.run(150);
        g.c(0).send_projectile(1, ShotKind::Flying, 0, 0x77, {40, 0, 0}, {250, 0, 0}); g.run(40);
        g.c(0).send_projectile(1, ShotKind::Exploded, 3, 0x77, {46, 0, 0}, {}); g.run(250);
        const int left = g.c(1).health();
        CHECK(g.ends(1, ShotKind::Flying) == 1 && g.ends(1, ShotKind::Exploded) == 1 && left < 100);
        g.c(0).launch_projectile(2, {1, 0, 0}); g.run(200);
        g.c(0).send_projectile(2, ShotKind::Exploded, 3, 0x77, {46, 0, 0}, {}); g.run(250); // nothing was heard of its flight
        CHECK(g.ends(1, ShotKind::Exploded) == 2 && g.c(1).health() < left);
        // One that begins nowhere near the hand, or got there faster than anything flies, is shown to nobody.
        g.c(0).send_projectile(3, ShotKind::Flying, 0, 0x77, {40, 0, 0}, {}); g.run(50);
        g.c(0).send_projectile(3, ShotKind::Exploded, 0, 0x77, {48, 0, 0}, {}); g.run(150);
        g.c(0).launch_projectile(4, {1, 0, 0});
        g.c(0).send_projectile(4, ShotKind::Exploded, 0, 0x77, {120, 0, 0}, {}); g.run(50);
        CHECK(g.ends(1, ShotKind::Flying) == 1 && g.ends(1, ShotKind::Exploded) == 2 && g.finish().blasts == 2);
    }
    { // each world has its own mission; one goes with the player whose game runs it
        Party g(3, [](ServerConfig& c) {
            c.script_text = R"lua(
                on("mission", function(state, name, part, owner, world) log("told", state, name, world) end)
                on("command", function(name, rest)
                    if name == "party" then log("party", mission_start("Party", "", 7), mission_start("Party", "", 7)) return true end
                    if name == "all" then log("all", mission_end(true, 7), mission_start("All", "")) return true end
                    if name == "which" then local m, n = mission(5), mission(6) log("which", m and m.name, m and m.world, n and n.name) return true end
                end)
            )lua";
        });
        const auto name = [&](int i) { return g.c(i).mission().state == MissionSt::Running ? g.c(i).mission().name : std::string("-"); };
        g.run(300);
        g.server->command("world p1 5"); g.run(400);
        g.c(0).report_mission(MissionSt::Running, 0, false, "First", "get there"); g.run(300);
        CHECK(name(0) == "First" && name(1) == "-" && name(2) == "First");
        g.c(1).report_mission(MissionSt::Running, 0, false, "Second", ""); g.run(300);
        CHECK(name(0) == "First" && name(1) == "Second" && name(2) == "First");
        g.server->command("which"); g.run(100);
        CHECK(g.logged("which Second 5 nil") == 1 && g.logged("told running First 0") == 1 && g.logged("told running Second 5") == 1);
        g.server->command("world p2 5"); g.run(400);
        CHECK(name(2) == "Second"); // who comes is shown what runs there
        g.add("late", {9, 0, 0}); g.run(400);
        CHECK(name(3) == "First");
        g.server->command("world p1 6"); g.run(400); // its host goes on: the mission with it
        CHECK(name(1) == "Second" && name(2) == "-" && name(0) == "First");
        g.server->command("world p1 0"); g.run(400); // where another one runs: its own is over
        CHECK(name(1) == "First" && name(0) == "First");
        g.c(0).report_mission(MissionSt::Passed, 0, false, "First", ""); g.run(300);
        CHECK(g.c(3).mission().state == MissionSt::Passed && g.c(2).mission().state != MissionSt::Passed);
        g.server->command("world p2 7"); g.run(300);
        g.server->command("party"); g.run(200);
        CHECK(g.logged("party true false") == 1 && name(2) == "Party" && name(0) == "-");
        g.c(0).report_mission(MissionSt::Running, 0, false, "Third", ""); g.run(300);
        CHECK(name(0) == "Third" && name(2) == "Party");
        g.server->command("all"); g.run(300);
        CHECK(g.logged("all true true") == 1);
        for (int i = 0; i < 4; ++i) CHECK(name(i) == "All");
    }
    { // a game that cannot let its player die says so, and is brought back without
        Party g(2, [](ServerConfig& c) { c.respawn_ms = 300; c.walls = false; c.hit_damage = 100; });
        g[1].has_game({}); g[1].pos = {10, 0, 0};
        g.run(400);
        g.c(0).send_fire(now_us(), g[0].pos, {1, 0, 0}, 100); g.run(1000);
        CHECK(g.c(1).dead());
        Ready q;
        q.kind = ClientKind::Game; q.build = 1; q.on = kAbleAll; q.lost = kAbleDying; q.can = kAbleAll & ~kAbleDying;
        g.c(1).report_ready(q); g.run(700);
        CHECK(!g.c(1).dead() && g.logged("without having died") == 1);
    }
    { // a game is told to clear its own street only where somebody fills it
        Party g(2);
        Ready bot, q;
        bot.kind = ClientKind::Headless;
        q.kind = ClientKind::Game; q.build = 1; q.can = kAbleAll; q.on = kAbleAll & ~kAbleStreet;
        g.c(0).report_ready(bot); g.c(1).report_ready(q);
        g.run(700);
        CHECK(g.c(0).authority() && !g.c(1).authority() && !g.c(1).street_elsewhere()); // a bot that lists nothing
        g[0].list = {listed(3, Kind::Ped, 0x50, {4, 4, 0})};
        g.run(500);
        CHECK(g.c(1).street_elsewhere() && !g.c(0).street_elsewhere());
        g[1].pos = {900, 0, 0}; g[1].flags = kFlagTeleport; g.run(60); g[1].flags = 0; g.run(500);
        CHECK(!g.c(1).street_elsewhere() && !g.c(1).authority());
        g.run(800); // (one jump a second)
        q.on = kAbleAll;
        g.c(0).report_ready(q); g[0].list.clear(); g[1].pos = {3, 0, 0}; g[1].flags = kFlagTeleport; g.run(60); g[1].flags = 0; g.run(700);
        CHECK(g.c(0).authority() != g.c(1).authority() && g.c(0).street_elsewhere() == g.c(1).authority() && g.c(1).street_elsewhere() == g.c(0).authority()); // a game that shares fills it, whatever it lists just now
    }
    { // a crowd's worth of news at once: several events share a packet, and each is heard once, in order
        Party g(8, [](ServerConfig& c) { c.walls = false; c.hit_damage = 0; c.blast_damage = 0; });
        std::vector<int> heard;
        g.c(7).set_shot_hook([&](const Shot& x, uint64_t) { if (x.kind == ShotKind::Exploded) heard.push_back(x.shooter * 1000 + x.pid); });
        g.run(400);
        for (int i = 0; i < 7; ++i) for (uint8_t k = 1; k <= 4; ++k) {
            g.c(i).launch_projectile(k, g[i].pos);
            g.c(i).send_projectile(k, ShotKind::Exploded, 3, 0x77, g[i].pos + Vec3{1, 0, 0}, {});
        }
        g.run(500);
        CHECK(heard.size() == 28);
        std::sort(heard.begin(), heard.end());
        CHECK(std::unique(heard.begin(), heard.end()) == heard.end());
        uint8_t b[512]; // the wire: two in one packet, then what is none
        Writer w(b, sizeof b);
        put_reliable(w, 1, RelKind::Text, 0, "", 0, 0, "one", 0, 0, 0);
        put_reliable(w, 2, RelKind::Hit, 3, "", 4, 80, "", 20, 5, 0);
        ReliableMsg m;
        Reader r(b, w.size());
        CHECK(decode_next(m, r) && m.id == 1 && m.text == "one" && decode_next(m, r) && m.id == 2 && m.kind == RelKind::Hit && m.damage == 20 && m.life == 5 && !r.left());
        Reader cut(b, w.size() - 1);
        CHECK(decode_next(m, cut) && !decode_next(m, cut));
    }
    { // a hit nobody was asked about is counted, by why
        Party g(3, [](ServerConfig& c) { c.hit_damage = 0; });
        g[1].pos = {10, 0, 0}; g[2].pos = {5, 5, 0};
        g.run(400);
        g.c(0).send_fire(now_us(), g[0].pos, {1, 0, 0}, 100); g.run(100);
        g[2].has_game([](const LookMsg&) { return Sight::Open; }); g.run(200);
        g[0].pos = {9, 0, 0}; g.run(1200);
        g.c(0).send_fire(now_us(), g[0].pos, {1, 0, 0}, 100); g.run(100);
        for (int i = 0; i < 70; ++i) { g.c(0).send_fire(now_us(), {7, 0, 0}, {1, 0, 0}, 100); g.run(52); }
        const ServerStats& st = g.finish();
        CHECK(st.walls_alone == 1 && st.walls_near == 1 && st.walls_busy == 0 && st.walls_full == 0);
        CHECK(st.hits + st.walls_stopped + st.walls_moved == st.walls_asked + st.walls_alone + st.walls_near + st.walls_busy + st.walls_full);
        CHECK(st.wall_us.capacity() >= 100'000);
    }
}

// A client without a game has no street to show: a game near it has it, whoever came first.
static void test_street_needs_a_game() {
    Party g(2);
    Ready bot;
    bot.kind = ClientKind::Headless;
    g.run(300);
    const int first = g.c(0).id() < g.c(1).id() ? 0 : 1, second = 1 - first;
    CHECK(g.c(first).authority() && !g.c(second).authority());
    g.c(first).report_ready(bot);
    g[second].has_game({});
    g.run(700);
    CHECK(!g.c(first).authority() && g.c(second).authority());
    g[first].pos = {600, 0, 0}; g[first].flags = kFlagTeleport;
    g.run(700);
    CHECK(g.c(first).authority() && g.c(second).authority()); // alone there, it keeps what it had: bots can fill a street for a test
}

// Getting into a car is shown from its first step: which car, which seat.
static void test_boarding() {
    Party g(2);
    const int host = g.c(0).authority() ? 0 : 1, guest = 1 - host;
    g[0].pos = {0, 0, 0}; g[1].pos = {4, 0, 0};
    OwnedEntity e;
    e.k = 7; e.kind = Kind::Vehicle; e.model = 0x900; e.pos = {2, 2, 0};
    g[host].list.push_back(e);
    g.run(600);
    uint16_t car = kNoLink;
    for (uint16_t id : g.c(guest).live()) if (is_entity(id)) car = id;
    CHECK(car != kNoLink);
    const auto into = [&](int who) { const Replica* r = g.seen(1 - who, who); return r ? std::make_pair(r->meta.car, static_cast<int>(r->meta.seat)) : std::make_pair(uint16_t{1}, -1); };
    g[guest].meta.car = car; g[guest].meta.seat = 1; // by its id
    g[host].meta.car = 7; g[host].meta.seat = 0;     // a car of its own street: by its index
    g.run(300);
    CHECK(into(guest) == std::make_pair(car, 1) && into(host) == std::make_pair(car, 0));
    const Replica* stands = shown(g.c(guest), car);
    CHECK(stands && stands->valid && g.c(host).my_car() == kNoLink); // nobody has it yet: it stands there still
    g[guest].meta.car = kNoLink; g[guest].meta.seat = 0; // it thinks better of it
    g[host].flags = kFlagVehicle; g[host].meta.model2 = 0x900; g[host].meta.car = kNoLink; // and this one is in
    g[host].list.clear(); g[host].pos = {2, 2, 0};
    g.run(300);
    CHECK(into(guest).first == kNoLink);
    g[guest].pos = {60, 0, 0}; g[guest].meta.car = car; // not from over there
    g.run(2300);
    CHECK(into(guest).first == kNoLink && g.finish().violations == 0);
}

// The engine's health travels beside the body's, through a hand-over too, in whatever unit the game has.
static void test_engine_health() {
    Party g(2);
    g[0].flags = kFlagVehicle; g[0].meta.model = 1; g[0].meta.model2 = 0x777;
    g[0].detail.known = kCarEngine; g[0].detail.on = kCarEngine;
    g[0].meta.look.known = kLookHealth | kLookEngine; g[0].meta.look.health = 900; g[0].meta.look.engine = 340;
    g.run(400);
    const Replica* r = g.seen(1, 0);
    CHECK(r && (r->meta.look.known & kLookEngine) && r->meta.look.engine == 340 && r->meta.look.health == 900);
    const uint16_t car = g.c(0).my_car();
    OwnedEntity left; // it gets out: the car stands there as it was
    left.k = kParkedK; left.kind = Kind::Vehicle; left.model = 0x777; left.has_detail = true; left.look = g[0].meta.look;
    g[0].flags = 0; g[0].meta = {}; g[0].meta.model = 1; g[0].detail = {}; g[0].list.push_back(left);
    g.run(500);
    const Replica* p = shown(g.c(1), car);
    CHECK(p && p->meta.look.engine == 340);

    vmp::EngineUnit u;
    uint16_t w = 0;
    CHECK(!u.to_wire(1000, w)); // not known yet: nothing is said
    for (int i = 0; i < 3; ++i) u.look(1000, 1);
    u.look(400, 1); u.look(1000, 0.5f); // a car that is not whole settles nothing
    CHECK(u.full() == 0);
    u.look(1000, 1);
    CHECK(u.full() == 1000 && u.to_wire(456, w) && w == 460 && u.to_game(460) == 460 && u.to_wire(-3000, w) && w == 0 && !u.to_wire(NAN, w));
    vmp::EngineUnit one;
    for (int i = 0; i < 4; ++i) one.look(1, 1);
    CHECK(one.full() == 1 && one.to_wire(0.456f, w) && w == 460 && std::fabs(one.to_game(460) - 0.46f) < 1e-5f && !one.to_wire(1000, w));
}

int main(int argc, char** argv) {
    if (argc == 3 && std::strcmp(argv[1], "--ini-password") == 0) { // for tests/friend_pack.py
        for (const auto& [k, v] : vmp::ini_pairs(slurp(argv[2]))) if (k == "password") std::printf("%s\n", to_hex(reinterpret_cast<const uint8_t*>(v.data()), v.size()).c_str());
        return 0;
    }
    test_wire();
    test_messages();
    test_predictor();
    test_crypto();
    test_fuzz();
    test_loopback();
    test_movement_limits();
    test_handshake_restart();
    test_address_change();
    test_address_takeover();
    test_settings_file();
    test_server_addresses();
    test_mission_of_its_world();
    test_wire_print();
    test_version_and_noise();
    test_ipv6();
    test_join_limiter();
    test_portmap();
    test_entities();
    test_missions();
    test_ids_health_mission();
    test_blast();
    test_away_worlds_marks();
    test_fire_twice();
    test_mission_removals_under_budget();
    test_metadata_first_copy_lost();
    test_sync2_wire();
    test_sync2();
    test_hurt_in_snapshots();
    test_snapshot_wrap_and_expiry();
    test_harm_after_many_replicas();
    test_reliable_reorder();
    test_shot_across_teleport();
    test_shot_judging();
    test_health();
    test_admin();
    test_world();
    test_identity();
    test_join_churn();
    test_saved_records();
    test_live_names();
    test_projectile_hop();
    test_away_jump();
    test_connect_replay();
    test_script();
    test_sealed_fuzz();
    test_reliable_lane_wrap();
    test_mission_end_lost();
    test_mark_locale();
    test_script_limits();
    test_carjack_host_vars_harm();
    test_passenger_distance();
    test_car_of_a_gone_id();
    test_many_hand_overs();
    test_one_to_a_seat();
    test_damage_survives_combat_backlog();
    test_hand_over_hold();
    test_adaptive_horizon();
    test_interest_ahead();
    test_world_delta();
    test_track_and_replay();
    test_ready();
    test_world_format();
    test_player_cap();
    test_worlds_saved();
    test_projectile_end();
    test_world_step();
    test_host_stays();
    test_turned_away();
    test_paused_client();
    test_car_outlives_exit();
    test_seat_told();
    test_marks_and_uses();
    test_tick_budgets();
    test_chat_missed();
    test_plugin_boxes();
    test_car_work();
    test_fate();
    test_death_is_seen();
    test_signal_of_its_world();
    test_seats_of_the_car();
    test_harm_waits_for_room();
    test_boarding();
    test_walls();
    test_street_needs_a_game();
    test_walk_late();
    test_review16();
    test_mixed_targets();
    test_review17();
    test_review15();
    test_gait();
    test_engine_health();
    if (!temp_dir().empty()) std::filesystem::remove_all(temp_dir());
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
