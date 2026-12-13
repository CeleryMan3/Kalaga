// mp-bot: a test player for one PC. It joins the server and shadows the first other
// player it sees: same movement, a fixed offset to the side. In the game that is a
// second character walking beside you.
//   mp-bot [--server IP:PORT] [--name NAME] [--offset METRES] [--at X Y Z] [--password TEXT]
// With --replay it does what one player did, some seconds later: walks, drives, changes
// seats, gets out and leaves its car there (which that player can take).
//   mp-bot --replay NAME [--delay SECONDS] [--take-cars] [--trace FILE.csv]
// NAME may be "any": the first player it sees. --take-cars: standing beside a car someone
// left, it gets in, drives it a few metres and back, and leaves it. --trace: what it does and
// where, ten times a second.
#include "client_core.hpp"
#include "replay.hpp"
#include "udp.hpp"

#include <atomic>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <random>
#include <thread>

using namespace mp;
static std::atomic<bool> g_stop{false};

int main(int argc, char** argv) {
    std::string server = "127.0.0.1:30120", name = "shadow", password;
    float offset = 2.0f;
    Vec3 start; // --at X Y Z: where it waits until it sees someone (it is only told of who is near)
    std::string identity, follow, trace;
    ReplayConfig rc;
    for (int i = 1; i < argc; ++i) {
        auto arg = [&](const char* n) { return std::strcmp(argv[i], n) == 0 && i + 1 < argc; };
        if (arg("--server")) server = argv[++i];
        else if (arg("--name")) name = argv[++i];
        else if (arg("--password")) { password = argv[++i]; if (!valid_password(password)) { std::fprintf(stderr, "--password: %s\n", kPasswordRule); return 2; } }
        else if (arg("--offset")) offset = static_cast<float>(std::atof(argv[++i]));
        else if (std::string(argv[i]) == "--at" && i + 3 < argc) { start = {static_cast<float>(std::atof(argv[i + 1])), static_cast<float>(std::atof(argv[i + 2])), static_cast<float>(std::atof(argv[i + 3]))}; i += 3; }
        else if (arg("--replay")) follow = argv[++i];
        else if (arg("--delay")) rc.delay_s = static_cast<float>(std::atof(argv[++i]));
        else if (arg("--trace")) trace = argv[++i];
        else if (std::string(argv[i]) == "--take-cars") rc.take_cars = true;
        else if (arg("--identity")) identity = argv[++i]; // 64 hex digits: this bot's own key
        else { std::fprintf(stderr, "unknown argument: %s\n", argv[i]); return 2; }
    }
    // Said here, not by silence: the server drops a Connect with a bad name without a word, and
    // a key that is not 64 hex digits would quietly make this bot one without an identity.
    if (!valid_name(name)) { std::fprintf(stderr, "--name wants 1 to %zu letters, digits, '_', '.' or '-'\n", kMaxName); return 2; }
    uint8_t seed[32];
    if (!identity.empty() && !from_hex(identity, seed, 32)) { std::fprintf(stderr, "--identity wants 64 hex digits\n"); return 2; }
    if (!std::isfinite(offset) || !world_pos(start)) { std::fprintf(stderr, "--offset and --at want numbers inside the world\n"); return 2; }
    if (!(rc.delay_s >= 0.2f && rc.delay_s <= 60.0f)) { std::fprintf(stderr, "--delay wants 0.2 to 60 seconds\n"); return 2; }
    if (follow.empty() && (rc.take_cars || !trace.empty())) { std::fprintf(stderr, "--take-cars and --trace go with --replay NAME\n"); return 2; }
    if (!follow.empty() && follow != "any" && !valid_name(follow)) { std::fprintf(stderr, "--replay wants a player's name, or any\n"); return 2; }
    rc.offset = {offset, 0, 0};
    rc.car_beside = 4.5f; // its car is another one than yours: not inside it
    Replay replay(rc);
    const auto began = std::chrono::steady_clock::now();
    auto clock_s = [&] { return std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count(); };
    replay.say = [&](const std::string& t) { std::printf("[%7.2f] %s\n", clock_s(), t.c_str()); std::fflush(stdout); };
    FILE* csv = nullptr;
    if (!trace.empty()) {
        if (!(csv = std::fopen(trace.c_str(), "w"))) { std::fprintf(stderr, "cannot write %s\n", trace.c_str()); return 1; }
        std::fputs("time_s,mode,x,y,z,car_said,car_given,lead_x,lead_y,lead_z,lead_car,lead_seat,recorded,refused,rtt_ms\n", csv);
    }
    Addr sa;
    if (!parse_endpoint(server, sa)) { std::fprintf(stderr, "--server wants IP:PORT, NAME:PORT or [IPv6]:PORT\n"); return 2; }
    UdpSocket sock;
    if (!sock.open(sa.v4() ? "0.0.0.0" : "::", 0)) { std::fprintf(stderr, "cannot open a socket\n"); return 1; }
    ClientConfig cc;
    cc.name = name;
    cc.password = password;
    cc.identity = identity;
    std::random_device rd;
    auto send = [&](const uint8_t* d, size_t n) { sock.send(d, n, sa); };
    auto core_p = std::make_unique<ClientCore>(cc, (static_cast<uint64_t>(rd()) << 32) | rd(), send);
    std::signal(SIGINT, [](int) { g_stop = true; });
    std::signal(SIGTERM, [](int) { g_stop = true; });
    Ready headless;
    headless.kind = ClientKind::Headless;
    uint8_t buf[2048];
    bool was = false, placed = false, warned = false, text_hooked = false;
    Vec3 last;
    uint64_t last_print = 0, next_trace_us = 0;
    uint16_t followed = kNoLink; // --replay: the slot of the player it follows
    uint8_t followed_gen = 0;
    while (!g_stop) {
        uint64_t now = now_us();
        // The server went away (restart, timeout): start a new session.
        if (core_p->closed() && (core_p->bye() == Bye::Kicked || core_p->bye() == Bye::Banned)) {
            std::printf(core_p->bye() == Bye::Kicked ? "kicked by the server\n" : "banned by the server\n");
            return 1;
        }
        // Someone else came with this name: to come back would throw them out, and they us, for ever.
        if (core_p->closed() && core_p->bye() == Bye::Gone) {
            static int gone = 0;
            std::printf("another '%s' joined in our place (start each bot with a --name of its own)\n", name.c_str()); std::fflush(stdout);
            if (++gone >= 3) return 1;
            std::this_thread::sleep_for(std::chrono::seconds(3));
        }
        if (core_p->closed() || (core_p->connected() && now - core_p->last_recv_us() > 5'000'000)) {
            core_p = std::make_unique<ClientCore>(cc, (static_cast<uint64_t>(rd()) << 32) | rd(), send);
            placed = false; was = false;
            replay.reset(); followed = kNoLink;
        }
        ClientCore& core = *core_p;
        core.report_ready(headless);
        Addr from;
        for (int n; (n = sock.recv(buf, sizeof buf, from)) >= 0;) core.on_packet(buf, static_cast<size_t>(n), now);
        core.update(now);
        if (!core.connected()) text_hooked = false;
        else if (!text_hooked) { text_hooked = true; core_p->set_text_hook([](const std::string& t) { std::printf("server: %s\n", t.c_str()); std::fflush(stdout); }); }
        if (core.connected() != was) { was = core.connected(); std::printf(was ? "connected as player %u\n" : "disconnected\n", core.id()); std::fflush(stdout); }
        if (core.rejected()) { std::printf("turned away: %s\n", core.refusal_line().c_str()); return 1; }
        if (core.server_protocol() && !warned) {
            warned = true;
            std::printf("the server speaks protocol %d, this bot %d: update the older one\n", core.server_protocol(), kProtocol);
            std::fflush(stdout);
        }
        if (core.connected() && !follow.empty()) {
            const auto& reps = core.replicas();
            auto here = [&](uint16_t id) { return reps[id].valid && now - reps[id].updated_local_us < 10'000'000; };
            if (followed != kNoLink && (!reps[followed].joined || reps[followed].gen != followed_gen)) { std::printf("'%s' left\n", follow.c_str()); std::fflush(stdout); followed = kNoLink; replay.reset(); core.set_record_hook({}); }
            if (followed == kNoLink)
                for (uint16_t id : core.live())
                    if (!is_entity(id) && here(id) && (follow == "any" || reps[id].name == follow)) {
                        followed = id; followed_gen = reps[id].gen;
                        std::printf("replaying '%s' %.1f s later\n", reps[id].name.c_str(), static_cast<double>(rc.delay_s)); std::fflush(stdout);
                        core.set_record_hook([&, id](uint16_t who, const Replica& r, uint64_t) { if (who == id && core_p->clock_ready()) replay.record(r, core_p->server_time(now_us())); });
                        break;
                    }
            if (followed != kNoLink && reps[followed].valid && core.clock_ready()) replay.record(reps[followed], core.server_time(now));
            if (!core.clock_ready() || followed == kNoLink || !replay.step(now, core)) core.send_state(now, placed ? last : start, {}, 0, placed ? 0 : kFlagTeleport);
            else { last = replay.pos(); placed = true; }
            if (csv && now >= next_trace_us) {
                next_trace_us = now + 100'000;
                const Replica none, &r = followed == kNoLink ? none : reps[followed];
                std::fprintf(csv, "%.3f,%s,%.2f,%.2f,%.2f,%d,%d,%.2f,%.2f,%.2f,%d,%d,%zu,%d,%.1f\n", clock_s(), Replay::mode_name(replay.mode()), last.x, last.y, last.z,
                             replay.car() == kNoLink ? -1 : replay.car(), core.my_car() == kNoLink ? -1 : core.my_car(), r.sample.pos.x, r.sample.pos.y, r.sample.pos.z,
                             r.meta.car == kNoLink ? -1 : r.meta.car, r.meta.seat, replay.recorded(), replay.counts().refused, core.rtt_ms());
            }
            if (now - last_print > 10'000'000) {
                last_print = now;
                if (csv) std::fflush(csv);
                const Replay::Counts& n = replay.counts();
                std::printf("[%7.2f] %s at %.1f %.1f %.1f; cars %d, claimed %d (given %d, refused %d), taken from it %d, rides %d, rtt %.1f ms\n", clock_s(), Replay::mode_name(replay.mode()),
                            last.x, last.y, last.z, n.boarded, n.claims, n.given, n.refused, n.lost, n.rides, core.rtt_ms());
                std::fflush(stdout);
            }
        } else if (core.connected()) {
            const Replica* lead = nullptr;
            uint16_t lead_id = 0;
            const auto& reps = core.replicas();
            for (uint16_t id : core.live())
                if (!is_entity(id) && now - reps[id].updated_local_us < 2'000'000 && (!lead || id < lead_id)) { lead = &reps[id]; lead_id = id; }
            if (lead) {
                Vec3 p = core.render_pos(*lead, now);
                Vec3 at{p.x + offset, p.y, p.z};
                bool jump = !placed || (at - last).length() > 20.0f; // the first placement, or the leader teleported
                core.send_state(now, at, lead->sample.vel, core.render_heading(*lead, now), static_cast<uint8_t>(jump ? kFlagTeleport : 0));
                last = at; placed = true;
                if (now - last_print > 5'000'000) {
                    last_print = now;
                    std::printf("shadowing '%s' at %.1f %.1f %.1f, rtt %.1f ms\n", lead->name.c_str(), p.x, p.y, p.z, core.rtt_ms());
                    std::fflush(stdout);
                }
            } else {
                core.send_state(now, placed ? last : start, {}, 0, 0); // keeps the session alive until someone is in range
            }
        }
        std::this_thread::sleep_for(std::chrono::microseconds(16'000));
    }
    core_p->disconnect();
    if (csv) std::fclose(csv);
    return 0;
}
