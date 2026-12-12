// mp-bot: a test player for one PC. It joins the server and shadows the first other
// player it sees: same movement, a fixed offset to the side. In the game that is a
// second character walking beside you.
//   mp-bot [--server IP:PORT] [--name NAME] [--offset METRES] [--at X Y Z] [--password TEXT]
#include "client_core.hpp"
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
    std::string identity;
    for (int i = 1; i < argc; ++i) {
        auto arg = [&](const char* n) { return std::strcmp(argv[i], n) == 0 && i + 1 < argc; };
        if (arg("--server")) server = argv[++i];
        else if (arg("--name")) name = argv[++i];
        else if (arg("--password")) password = argv[++i];
        else if (arg("--offset")) offset = static_cast<float>(std::atof(argv[++i]));
        else if (std::string(argv[i]) == "--at" && i + 3 < argc) { start = {static_cast<float>(std::atof(argv[i + 1])), static_cast<float>(std::atof(argv[i + 2])), static_cast<float>(std::atof(argv[i + 3]))}; i += 3; }
        else if (arg("--identity")) identity = argv[++i]; // 64 hex digits: this bot's own key
        else { std::fprintf(stderr, "unknown argument: %s\n", argv[i]); return 2; }
    }
    // Said here, not by silence: the server drops a Connect with a bad name without a word, and
    // a key that is not 64 hex digits would quietly make this bot one without an identity.
    if (!valid_name(name)) { std::fprintf(stderr, "--name wants 1 to %zu letters, digits, '_', '.' or '-'\n", kMaxName); return 2; }
    uint8_t seed[32];
    if (!identity.empty() && !from_hex(identity, seed, 32)) { std::fprintf(stderr, "--identity wants 64 hex digits\n"); return 2; }
    if (!std::isfinite(offset) || !world_pos(start)) { std::fprintf(stderr, "--offset and --at want numbers inside the world\n"); return 2; }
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
    uint8_t buf[2048];
    bool was = false, placed = false, warned = false, text_hooked = false;
    Vec3 last;
    uint64_t last_print = 0;
    while (!g_stop) {
        uint64_t now = now_us();
        // The server went away (restart, timeout): start a new session.
        if (core_p->closed() && (core_p->bye() == Bye::Kicked || core_p->bye() == Bye::Banned)) {
            std::printf(core_p->bye() == Bye::Kicked ? "kicked by the server\n" : "banned by the server\n");
            return 1;
        }
        if (core_p->closed() || (core_p->connected() && now - core_p->last_recv_us() > 5'000'000)) {
            core_p = std::make_unique<ClientCore>(cc, (static_cast<uint64_t>(rd()) << 32) | rd(), send);
            placed = false;
        }
        ClientCore& core = *core_p;
        Addr from;
        for (int n; (n = sock.recv(buf, sizeof buf, from)) >= 0;) core.on_packet(buf, static_cast<size_t>(n), now);
        core.update(now);
        if (!core.connected()) text_hooked = false;
        else if (!text_hooked) { text_hooked = true; core_p->set_text_hook([](const std::string& t) { std::printf("server: %s\n", t.c_str()); std::fflush(stdout); }); }
        if (core.connected() != was) { was = core.connected(); std::printf(was ? "connected as player %u\n" : "disconnected\n", core.id()); std::fflush(stdout); }
        if (core.rejected()) { std::printf("rejected by the server: it is full, the name is taken, or the name is kept for another identity key\n"); return 1; }
        if (core.server_protocol() && !warned) {
            warned = true;
            std::printf("the server speaks protocol %d, this bot %d: update the older one\n", core.server_protocol(), kProtocol);
            std::fflush(stdout);
        }
        if (core.connected()) {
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
    return 0;
}
