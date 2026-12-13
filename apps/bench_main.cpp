// mp-bench: N headless clients against a real server over real UDP sockets, with
// simulated latency, jitter and loss on every client's link, and ground truth for
// every player (they all live in this process), so prediction error is measured,
// not guessed.
//
//   mp-bench --clients 100 --scenario city|crowd --duration 60 --warmup 10
//            --rtt-ms 20 --jitter-ms 2 --loss 0.1 --seed 42 --predict auto|accel|vel|none
//            [--server IP:PORT]   (default: a server started inside this process)
//            [--send-rate 60] [--tick-rate 60] [--out report.json]
//            [--up-ms N] [--down-ms N]   each way's delay on its own, instead of half of --rtt-ms each:
//                             a client works out the server's clock as if both ways took the same time
//            [--mirror]       with those: every second player has them the other way round (the same
//                             error on both ends cancels out; this is the case where it does not)
//            [--script FILE]  the server runs this game mode: what it costs a tick
//            [--flood 0]      this many packets a second of noise from a stranger
//            [--burst-ms 0]   loss comes in bursts this long on average (0: each packet on its own)
//            [--churn 0]      this many percent of the players leave and join again every minute
//            [--shooters 0]   this many percent of the players fire twice a second at the nearest player
//            [--busy]         what players do besides moving: aim and car switches that change, a horn,
//                             a thrown thing every two seconds from the shooters, a chat line now and then
//            [--npcs 0]       every player's game shares this many street pedestrians (at most 40)
//            [--witnesses 0]  this many percent of the players are games that can be asked about walls: they look 60 times a
//                             second and say the way is open. Reported: how long a verdict takes, and questions nobody answered
//            [--carjack]      street authorities stand a car beside other players, who take it: how long the hand-over takes.
//                             The run fails unless 20 were tried, 99% were given, and 95% of those within 250 ms and a round trip
//            [--fixed-horizon] every replica is carried forward the connection's whole horizon (no adaptive shortening)
#include "client_core.hpp"
#include "server.hpp"
#include "udp.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <queue>
#include <random>
#include <thread>
#include <unordered_map>
#include <sys/epoll.h>
#include <unistd.h>

using namespace mp;

namespace {

struct Hist {
    double bucket; // width
    std::vector<uint64_t> counts;
    uint64_t n = 0;
    double max = 0;
    Hist(double bucket_width, size_t buckets) : bucket(bucket_width), counts(buckets + 1, 0) {}
    void add(double v) {
        size_t i = std::min(static_cast<size_t>(v / bucket), counts.size() - 1);
        counts[i]++; n++; max = std::max(max, v);
    }
    double pct(double p) const {
        if (!n) return 0;
        uint64_t want = static_cast<uint64_t>(p * static_cast<double>(n - 1)), seen = 0;
        for (size_t i = 0; i < counts.size(); ++i) { seen += counts[i]; if (seen > want) return (static_cast<double>(i) + 1) * bucket; }
        return max;
    }
};

struct Agent {
    Vec3 pos, wp;
    float heading = 0, speed = 0, cruise = 0, pause = 0;
    bool driver = false;
    Vec3 vel() const { return {speed * std::cos(heading), speed * std::sin(heading), 0}; }
};

struct Delayed {
    uint64_t at;
    std::vector<uint8_t> data;
    bool operator>(const Delayed& o) const { return at > o.at; }
};
using DelayQueue = std::priority_queue<Delayed, std::vector<Delayed>, std::greater<Delayed>>;

// One direction of one client's connection. Loss is either independent per packet, or
// (burst_us > 0) the line goes dead for a while: bursts start at the rate that gives the
// same average loss.
struct Link {
    uint64_t bad_until = 0, last = 0;
    template <typename Rng> bool drop(uint64_t now, double loss, double burst_us, Rng& rng) {
        if (loss <= 0) return false;
        std::uniform_real_distribution<double> u(0.0, 1.0);
        if (burst_us <= 0) return u(rng) < loss;
        if (now < bad_until) return true;
        double dt = last ? static_cast<double>(now - last) : 0.0;
        last = now;
        double rate = loss / (burst_us * (1.0 - std::min(loss, 0.9))); // bursts per microsecond of good time
        if (u(rng) < rate * dt) { bad_until = now + static_cast<uint64_t>(std::exponential_distribution<double>(1.0 / burst_us)(rng)); return true; }
        return false;
    }
};

struct SimClient {
    UdpSocket sock;
    std::unique_ptr<ClientCore> core;
    DelayQueue out, in;
    Link up, down;
    bool was_connected = false, shooter = false;
    uint64_t measure_from_us = 0; // others' pictures of this player count from here (a moment after it joined)
    uint64_t next_fire_us = 0, next_npc_us = 0, next_extra_us = 0, next_look_us = 0;
    bool witness = false;
    uint64_t shots = 0, hits = 0;
    unsigned throws = 0;
    uint64_t ends_seen = 0; // --busy: things of others it was told went off
    std::vector<Agent> npcs;
    std::vector<uint8_t> npc_gen;
    // --carjack: the car this client's street offers, and the one this player is taking.
    bool offer = false, taking = false, got = false;
    uint8_t offer_gen = 0;
    Vec3 offer_pos;
    uint64_t offer_until_us = 0, take_from_us = 0, next_take_us = 0;
    uint16_t take_id = kNoLink;
    int64_t clock_skew_us = 0; // this client's own clock is off by this much
    uint64_t next_send_us = 0;
    uint64_t connect_at_us = 0;
    double up_us = 0, down_us = 0; // this player's link, each way
    uint64_t local(uint64_t true_now) const { return static_cast<uint64_t>(static_cast<int64_t>(true_now) + clock_skew_us); }
};

struct Args {
    int clients = 100, duration = 60, warmup = 10, send_rate = 60, tick_rate = 60;
    double rtt_ms = 20, jitter_ms = 2, loss_pct = 0.1;
    uint64_t seed = 42;
    std::string scenario = "city", predict = "auto", server, out, send = "change";
    double burst_ms = 0, churn_pct = 0, shooters_pct = 0, witness_pct = 0;
    bool busy = false, fixed_horizon = false, carjack = false;
    int npcs = 0, flood = 0;
    double up_ms = -1, down_ms = -1; // <0: half of the rtt
    bool mirror = false;
    std::vector<std::string> scripts;
};

} // namespace

int main(int argc, char** argv) {
    Args a;
    for (int i = 1; i < argc; ++i) {
        auto arg = [&](const char* name) { return std::strcmp(argv[i], name) == 0 && i + 1 < argc; };
        if (arg("--clients")) a.clients = std::atoi(argv[++i]);
        else if (arg("--duration")) a.duration = std::atoi(argv[++i]);
        else if (arg("--warmup")) a.warmup = std::atoi(argv[++i]);
        else if (arg("--send-rate")) a.send_rate = std::atoi(argv[++i]);
        else if (arg("--tick-rate")) a.tick_rate = std::atoi(argv[++i]);
        else if (arg("--rtt-ms")) a.rtt_ms = std::atof(argv[++i]);
        else if (arg("--jitter-ms")) a.jitter_ms = std::atof(argv[++i]);
        else if (arg("--up-ms")) a.up_ms = std::max(0.0, std::atof(argv[++i]));
        else if (arg("--down-ms")) a.down_ms = std::max(0.0, std::atof(argv[++i]));
        else if (std::string(argv[i]) == "--mirror") a.mirror = true;
        else if (arg("--script")) a.scripts.push_back(argv[++i]);
        else if (arg("--flood")) a.flood = std::clamp(std::atoi(argv[++i]), 0, 1'000'000);
        else if (arg("--loss")) a.loss_pct = std::atof(argv[++i]);
        else if (arg("--seed")) a.seed = std::strtoull(argv[++i], nullptr, 10);
        else if (arg("--scenario")) a.scenario = argv[++i];
        else if (arg("--predict")) a.predict = argv[++i];
        else if (arg("--server")) a.server = argv[++i];
        else if (arg("--send")) a.send = argv[++i]; // change (default) or always
        else if (arg("--out")) a.out = argv[++i];
        else if (arg("--burst-ms")) a.burst_ms = std::atof(argv[++i]);
        else if (arg("--churn")) a.churn_pct = std::atof(argv[++i]);
        else if (arg("--shooters")) a.shooters_pct = std::atof(argv[++i]);
        else if (arg("--witnesses")) a.witness_pct = std::atof(argv[++i]);
        else if (std::string(argv[i]) == "--busy") a.busy = true;
        else if (std::string(argv[i]) == "--carjack") a.carjack = true;
        else if (std::string(argv[i]) == "--fixed-horizon") a.fixed_horizon = true;
        else if (arg("--npcs")) a.npcs = std::clamp(std::atoi(argv[++i]), 0, kMissionK0);
        else { std::fprintf(stderr, "unknown argument: %s\n", argv[i]); return 2; }
    }
    if (a.up_ms < 0) a.up_ms = a.rtt_ms / 2;
    if (a.down_ms < 0) a.down_ms = a.rtt_ms / 2;
    a.rtt_ms = a.up_ms + a.down_ms;
    if (!a.server.empty() && (!a.scripts.empty() || a.flood)) { std::fprintf(stderr, "--script and --flood are for the server in this process, not --server\n"); return 2; }
    Model model = a.predict == "none" ? Model::None : a.predict == "vel" ? Model::Velocity : a.predict == "accel" ? Model::Accel : Model::Auto;
    const bool crowd = a.scenario == "crowd";
    const float area = crowd ? 120.0f : 2000.0f; // side of the square everyone stays in

    // --- server ---
    std::unique_ptr<Server> server;
    std::thread server_thread;
    std::atomic<bool> stop{false};
    Addr server_addr;
    if (a.server.empty()) {
        ServerConfig sc;
        sc.bind = "127.0.0.1"; sc.port = 0; sc.tick_rate = a.tick_rate; sc.max_players = std::max(a.clients, 1);
        sc.send_on_change = a.send != "always";
        sc.scripts = a.scripts;
        sc.hit_damage = 0; // shots are measured, nobody dies of them
        server = std::make_unique<Server>(sc);
        if (!server->start()) { std::fprintf(stderr, "cannot start the server: %s\n", server->error().c_str()); return 1; }
        parse_addr("127.0.0.1", server->port(), server_addr);
        server_thread = std::thread([&] { server->run(stop); });
    } else {
        if (!parse_endpoint(a.server, server_addr)) { std::fprintf(stderr, "--server wants IP:PORT\n"); return 2; }
    }

    // --- clients and their ground truth ---
    std::mt19937_64 rng(a.seed);
    std::uniform_real_distribution<float> uni(0.0f, 1.0f);
    std::normal_distribution<double> gauss(0.0, 1.0);
    auto pick_waypoint = [&](Agent& g) {
        float reach = g.driver ? 600.0f : 60.0f;
        g.wp.x = std::clamp(g.pos.x + (uni(rng) * 2 - 1) * reach, 0.0f, area);
        g.wp.y = std::clamp(g.pos.y + (uni(rng) * 2 - 1) * reach, 0.0f, area);
        g.cruise = g.driver ? 15.0f + uni(rng) * 30.0f : 1.5f + uni(rng) * 4.5f;
    };
    std::vector<Agent> agents(static_cast<size_t>(a.clients));
    std::vector<std::unique_ptr<SimClient>> clients;
    const int poll_fd = ::epoll_create1(EPOLL_CLOEXEC); // which of them have something to read, asked once a step
    const uint64_t start = now_us();
    for (int i = 0; i < a.clients; ++i) {
        Agent& g = agents[static_cast<size_t>(i)];
        g.driver = uni(rng) < (crowd ? 0.1f : 0.3f);
        g.pos = {uni(rng) * area, uni(rng) * area, 0};
        g.heading = uni(rng) * 6.28f - 3.14f;
        pick_waypoint(g);
        auto c = std::make_unique<SimClient>();
        if (!c->sock.open("127.0.0.1", 0)) { std::fprintf(stderr, "cannot open client socket %d\n", i); return 1; }
        c->clock_skew_us = static_cast<int64_t>((uni(rng) - 0.5f) * 20e6f); // up to +/-10 s wrong
        c->connect_at_us = start + static_cast<uint64_t>(i) * 5000;         // a connection storm, not all in one instant
        c->up_us = (a.mirror && (i & 1) ? a.down_ms : a.up_ms) * 1000.0;
        c->down_us = (a.mirror && (i & 1) ? a.up_ms : a.down_ms) * 1000.0;
        c->shooter = uni(rng) * 100.0f < static_cast<float>(a.shooters_pct);
        if (c->shooter) c->next_extra_us = start + static_cast<uint64_t>(uni(rng) * 2'000'000.0f);
        if (c->shooter) c->next_fire_us = start + static_cast<uint64_t>(a.warmup) * 1'000'000 + static_cast<uint64_t>(uni(rng) * 500'000.0f); // not all in the same millisecond
        c->witness = a.witness_pct > 0 && uni(rng) * 100.0f < static_cast<float>(a.witness_pct); // (no draw without: the same run as before)
        c->npcs.resize(static_cast<size_t>(a.npcs));
        c->npc_gen.assign(static_cast<size_t>(a.npcs), 0);
        for (Agent& n : c->npcs) {
            n.pos = {g.pos.x + (uni(rng) * 2 - 1) * 40.0f, g.pos.y + (uni(rng) * 2 - 1) * 40.0f, 0};
            n.wp = n.pos; n.cruise = 1.0f + uni(rng) * 1.5f; n.heading = uni(rng) * 6.28f - 3.14f;
        }
        epoll_event ev{};
        ev.events = EPOLLIN; ev.data.u32 = static_cast<uint32_t>(i);
        if (poll_fd < 0 || ::epoll_ctl(poll_fd, EPOLL_CTL_ADD, c->sock.fd(), &ev) != 0) { std::fprintf(stderr, "cannot watch client socket %d\n", i); return 1; }
        clients.push_back(std::move(c));
    }
    const double jit = a.jitter_ms * 1000.0, loss = a.loss_pct / 100.0, burst_us = a.burst_ms * 1000.0;
    // A new session for client i: at the start, and again each time it leaves and comes back.
    auto make_core = [&](int i) {
        SimClient* raw = clients[static_cast<size_t>(i)].get();
        ClientConfig cc;
        cc.name = "bot" + std::to_string(i);
        cc.model = model;
        cc.adaptive_horizon = !a.fixed_horizon;
        raw->core = std::make_unique<ClientCore>(cc, rng(), [raw, &rng, &gauss, jit, loss, burst_us](const uint8_t* d, size_t n) {
            uint64_t t = now_us();
            if (raw->up.drop(t, loss, burst_us, rng)) return;
            raw->out.push({t + static_cast<uint64_t>(raw->up_us + std::fabs(gauss(rng)) * jit), std::vector<uint8_t>(d, d + n)});
        });
        raw->core->set_hit_hook([raw](uint16_t shooter, uint16_t) { if (shooter == raw->core->id()) raw->hits++; });
        raw->core->set_shot_hook([raw](const Shot& x, uint64_t) { if (x.kind == ShotKind::Exploded && x.shooter != raw->core->id()) raw->ends_seen++; });
        raw->was_connected = false;
        if (raw->witness) {
            Ready q;
            q.kind = ClientKind::Game; q.build = 1; q.on = q.can = kAbleAll;
            raw->core->report_ready(q);
        }
    };
    if (a.carjack) a.npcs = std::min(a.npcs, kMissionK0 - 1);
    for (int i = 0; i < a.clients; ++i) make_core(i);

    // --- measurements ---
    Hist err_walk(0.01, 5000), err_drive(0.01, 5000);   // metres, rendered position against the truth at the same instant
    Hist age(0.0001, 5000);                             // seconds: sample to arrival at the remote client
    Hist near_gap(0.001, 2000);                         // seconds between updates of a player closer than 60 m
    Hist err_npc(0.01, 5000);                           // metres, shared street pedestrians
    Hist rejoin(0.001, 10000);                          // seconds from asking to join again to being in
    Hist clock_err(0.00001, 10000);                     // seconds: a client's idea of server time against the truth
    Hist handover(0.001, 5000);                         // seconds from getting into a street car to the server giving it
    Hist late_by(0.0001, 5000);                         // seconds each step of this generator came late, while measuring
    double clock_sum = 0;                               // and which way it is off, seconds
    uint64_t corrections = 0, handover_failed = 0;      // players drawn over half a metre from where their next sample put them
    uint64_t handover_beaten = 0;                       // two reached for one car and the other got it: as it should be
    std::unordered_map<uint16_t, uint64_t> got_at;      // car -> when it was last given to someone
    uint64_t moving_looks = 0, underruns = 0;           // looks at a moving player; those past its newest sample's horizon (it stands still)
    uint64_t churns = 0, rejoin_failed = 0, shots_sent = 0, shot_hits = 0;
    // Coverage: every (viewer, player in range) pair looked at counts once, drawn or not. A replica
    // not updated for a second, or a player in range that is not shown at all, is not an error
    // left out of the numbers: it is counted here, and too many of them fail the run.
    uint64_t pairs = 0, stale_pairs = 0, missing_pairs = 0, npc_far = 0, npc_stale = 0;
    auto rss_mb = [] {
        long pages = 0, res = 0;
        if (FILE* f = std::fopen("/proc/self/statm", "r")) { if (std::fscanf(f, "%ld %ld", &pages, &res) != 2) res = 0; std::fclose(f); }
        return static_cast<double>(res) * static_cast<double>(sysconf(_SC_PAGESIZE)) / 1048576.0;
    };
    double rss_start = 0;
    std::vector<int> index_of_id(65536, -1);
    uint64_t measuring_from = start + static_cast<uint64_t>(a.warmup) * 1'000'000;
    bool measuring = false;
    auto hook_records = [&](int i) {
        SimClient* c = clients[static_cast<size_t>(i)].get();
        c->core->set_record_hook([&, c, i](uint16_t id, const Replica& rep, uint64_t prev_local) {
            if (!measuring || !c->core->clock_ready() || is_entity(id)) return;
            uint64_t t = now_us(); // the server shares this machine's monotonic clock, so sample times are comparable
            if (rep.corrected_m > 0.5f) corrections++;
            if (t > rep.sample.t_us) age.add(static_cast<double>(t - rep.sample.t_us) * 1e-6);
            int ti = index_of_id[id];
            if (ti >= 0 && prev_local && (agents[static_cast<size_t>(ti)].pos - agents[static_cast<size_t>(i)].pos).length() < 60.0f)
                near_gap.add(static_cast<double>(c->local(t) - prev_local) * 1e-6);
        });
    };
    for (int i = 0; i < a.clients; ++i) hook_records(i);

    // --- main loop: 1000 steps a second (truth and network), clients send at --send-rate ---
    std::atomic<uint64_t> flooded{0};
    std::thread flood;
    if (a.flood) flood = std::thread([&] { // noise of the sizes our own packets have, from one stranger
        UdpSocket sock;
        if (!sock.open("127.0.0.1", 0)) return;
        std::mt19937_64 noise(a.seed + 1);
        uint8_t junk[256];
        const uint64_t from = now_us();
        for (uint64_t sent = 0; !stop;) {
            const uint64_t due = (now_us() - from) * static_cast<uint64_t>(a.flood) / 1'000'000;
            for (; sent < due; ++sent) {
                for (size_t i = 0; i < sizeof junk; i += 8) { const uint64_t v = noise(); std::memcpy(junk + i, &v, 8); }
                // As a sealed message of some player's would begin: the server has to look closer to know it is none.
                junk[0] = kMagic & 0xFF; junk[1] = kMagic >> 8; junk[2] = kProtocol; junk[3] = static_cast<uint8_t>(Msg::State);
                junk[4] = static_cast<uint8_t>(noise() % static_cast<uint64_t>(std::max(a.clients, 1))); junk[5] = 0;
                sock.send(junk, 32 + noise() % 200, server_addr);
            }
            flooded = sent;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    const uint64_t step_us = 1000;
    const float dt = static_cast<float>(step_us) * 1e-6f;
    const uint64_t end = measuring_from + static_cast<uint64_t>(a.duration) * 1'000'000;
    const uint64_t send_period = 1'000'000u / static_cast<uint64_t>(std::max(a.send_rate, 1));
    const double churn_per_step = a.churn_pct / 100.0 / 60.0 / 1000.0;
    uint64_t next_step = start, steps = 0, late_steps = 0;
    std::vector<char> shown(static_cast<size_t>(a.clients)), ready(static_cast<size_t>(a.clients)); // (ready: something has come in on its socket)
    std::vector<epoll_event> events(static_cast<size_t>(a.clients));
    uint64_t next_rss_us = measuring_from + 60'000'000;
    uint8_t buf[2048];
    while (true) {
        uint64_t now = now_us();
        if (now >= end) break;
        if (now < next_step) { std::this_thread::sleep_for(std::chrono::microseconds(next_step - now)); now = now_us(); }
        if (now - next_step > 1000) late_steps++;
        if (measuring) late_by.add(static_cast<double>(now - std::min(now, next_step)) * 1e-6);
        steps++;
        next_step += step_us;
        if (now > next_step + 20 * step_us) { // a stall: the steps it jumped over are late steps too, not one
            const uint64_t skipped = (now - next_step) / step_us;
            late_steps += skipped; steps += skipped;
            if (measuring) for (uint64_t i = 0; i < skipped; ++i) late_by.add(static_cast<double>(skipped - i) * static_cast<double>(step_us) * 1e-6);
            next_step = now;
        }
        if (!measuring && now >= measuring_from) rss_start = rss_mb();
        if (now >= next_rss_us) { // a long run shows its memory once a minute: a leak is a line that keeps climbing
            if (now > measuring_from) { std::printf("memory after %llu min: %.1f MB\n", static_cast<unsigned long long>((now - measuring_from) / 60'000'000), rss_mb()); std::fflush(stdout); }
            next_rss_us += 60'000'000;
        }
        measuring = now >= measuring_from;

        for (Agent& g : agents) { // ground truth
            Vec3 to = g.wp - g.pos;
            float dist = std::sqrt(to.x * to.x + to.y * to.y);
            if (dist < (g.driver ? 15.0f : 2.0f)) {
                pick_waypoint(g);
                if (!g.driver && uni(rng) < 0.2f) g.pause = 1.0f + uni(rng) * 3.0f;
            }
            float want = wrap_angle(std::atan2(to.y, to.x) - g.heading);
            float max_turn = g.driver ? std::min(1.2f, 8.0f / std::max(g.speed, 1.0f)) : 3.0f;
            g.heading = wrap_angle(g.heading + std::clamp(want, -max_turn * dt, max_turn * dt));
            float target = g.cruise;
            if (g.pause > 0) { g.pause -= dt; target = 0; }
            else if (g.driver && std::fabs(want) > 0.5f) target = 8.0f;
            float up = g.driver ? 4.0f : 8.0f, down = g.driver ? 9.0f : 8.0f;
            g.speed += std::clamp(target - g.speed, -down * dt, up * dt);
            g.pos = g.pos + g.vel() * dt;
        }

        std::fill(ready.begin(), ready.end(), 0);
        for (int e = 0, got = ::epoll_wait(poll_fd, events.data(), a.clients, 0); e < got; ++e) ready[events[static_cast<size_t>(e)].data.u32] = 1;
        for (int i = 0; i < a.clients; ++i) {
            SimClient& c = *clients[static_cast<size_t>(i)];
            Agent& me = agents[static_cast<size_t>(i)];
            if ((steps + static_cast<uint64_t>(i)) % 10 == 0) // this game's street: slow walkers around their player, moved 100 times a second
                for (Agent& n : c.npcs) {
                    const float ndt = dt * 10.0f;
                    Vec3 to = n.wp - n.pos;
                    if (to.x * to.x + to.y * to.y < 1.0f) n.wp = {me.pos.x + (uni(rng) * 2 - 1) * 50.0f, me.pos.y + (uni(rng) * 2 - 1) * 50.0f, 0};
                    float want = wrap_angle(std::atan2(to.y, to.x) - n.heading);
                    n.heading = wrap_angle(n.heading + std::clamp(want, -3.0f * ndt, 3.0f * ndt));
                    n.speed += std::clamp(n.cruise - n.speed, -8.0f * ndt, 8.0f * ndt);
                    n.pos = n.pos + n.vel() * ndt;
                }
            auto flush = [&] {
                while (!c.out.empty() && c.out.top().at <= now) {
                    c.sock.send(c.out.top().data.data(), c.out.top().data.size(), server_addr);
                    c.out.pop();
                }
            };
            if (now < c.connect_at_us) { flush(); continue; } // (it has left: its goodbye still goes out)
            uint64_t local = c.local(now);
            c.core->update(local);
            Addr from;
            for (int n; ready[static_cast<size_t>(i)] && (n = c.sock.recv(buf, sizeof buf, from)) >= 0;) {
                if (c.down.drop(now, loss, burst_us, rng)) continue;
                c.in.push({now + static_cast<uint64_t>(c.down_us + std::fabs(gauss(rng)) * jit), std::vector<uint8_t>(buf, buf + n)});
            }
            while (!c.in.empty() && c.in.top().at <= now) {
                c.core->on_packet(c.in.top().data.data(), c.in.top().data.size(), local);
                c.in.pop();
            }
            if (c.core->connected()) {
                if (!c.was_connected) {
                    c.was_connected = true;
                    index_of_id[c.core->id()] = i;
                    c.measure_from_us = now + 1'500'000;
                    if (c.connect_at_us > start + static_cast<uint64_t>(a.clients) * 5000) rejoin.add(static_cast<double>(now - c.connect_at_us) * 1e-6);
                }
                const Agent& g = me;
                if (a.carjack && measuring && !g.driver) {
                    if (c.taking && !c.got && c.core->my_car() == c.take_id) { handover.add(static_cast<double>(now - c.take_from_us) * 1e-6); c.got = true; got_at[c.take_id] = now; }
                    if (c.taking && now - c.take_from_us > 2'000'000) { if (!c.got) { auto o = got_at.find(c.take_id); (o != got_at.end() && o->second + 1'000'000 > c.take_from_us ? handover_beaten : handover_failed)++; } c.taking = false; c.next_take_us = now + 1'000'000; }
                    if (!c.taking && now >= c.next_take_us && now + 3'000'000 < end) {
                        c.next_take_us = now + 50'000;
                        for (uint16_t id : c.core->live()) {
                            const Replica& r = c.core->replicas()[id];
                            if (!is_entity(id) || !r.has_meta || r.meta.kind != Kind::Vehicle || r.meta.owner == kNoLink || r.meta.owner == c.core->id() || r.meta.model != 0x900) continue;
                            if ((r.sample.pos - g.pos).length() > 6.0f) continue;
                            c.taking = true; c.got = false; c.take_id = id; c.take_from_us = now;
                            break;
                        }
                    }
                }
                if (now >= c.next_send_us) {
                    c.next_send_us = std::max(c.next_send_us + send_period, now - send_period);
                    Meta meta;
                    Detail det;
                    if (a.busy) {
                        const uint64_t beat = now / 200'000 + static_cast<uint64_t>(i);
                        if (g.driver) {
                            meta.model = 0x100; meta.model2 = 0x200 + static_cast<uint64_t>(i & 7);
                            det.known = kCarEngine | kCarLights | kCarHorn;
                            det.on = static_cast<uint8_t>(kCarEngine | ((beat / 25) & 1 ? kCarLights : 0) | (beat % 10 == 0 ? kCarHorn : 0));
                        } else {
                            det.ped = static_cast<uint8_t>(kPedArmed | (c.shooter ? kPedAim : 0));
                            if (c.shooter) det.yaw = static_cast<uint8_t>(beat * 8);
                        }
                    }
                    if (c.taking) { meta = {}; det = {}; meta.model = 0x100; meta.model2 = 0x900; meta.car = c.take_id; }
                    c.core->send_state(local, g.pos, g.vel(), g.heading, g.driver || c.taking ? kFlagVehicle : 0, meta, det);
                    if (a.busy && now >= c.next_extra_us) {
                        c.next_extra_us = now + 2'000'000;
                        if (c.shooter) { // a throw: it flies, then it goes off
                            const uint8_t pid = static_cast<uint8_t>(1 + c.throws++ % 255);
                            c.core->send_projectile(pid, ShotKind::Flying, 0, 0x1234, g.pos + Vec3{5, 0, 1}, {8, 0, 2});
                            c.core->send_projectile(pid, ShotKind::Exploded, 3, 0x1234, g.pos + Vec3{9, 0, 0}, {});
                        }
                        if (i % 25 == 0 && (now / 2'000'000) % 3 == 0) c.core->send_chat("a line from the benchmark");
                    }
                }
                if ((!c.npcs.empty() || a.carjack) && now >= c.next_npc_us && c.core->authority()) { // ten lists a second, as the game plugin sends them
                    c.next_npc_us = now + 100'000;
                    OwnedEntity list[kMaxOwned];
                    for (size_t k = 0; k < c.npcs.size(); ++k) {
                        Agent& n = c.npcs[k];
                        if ((n.pos - g.pos).length() > 150.0f) { // left behind: the game removes it and makes another near the player
                            n.pos = {g.pos.x + (uni(rng) * 2 - 1) * 40.0f, g.pos.y + (uni(rng) * 2 - 1) * 40.0f, 0};
                            n.wp = n.pos; n.speed = 0;
                            c.npc_gen[k] = static_cast<uint8_t>((c.npc_gen[k] + 1) & 15);
                        }
                        OwnedEntity& e = list[k];
                        e.k = static_cast<uint8_t>(k); e.gen = c.npc_gen[k]; e.kind = Kind::Ped; e.model = 0x5000 + k;
                        e.pos = n.pos; e.vel = n.vel(); e.heading = n.heading;
                    }
                    size_t n_list = c.npcs.size();
                    if (a.carjack) { // a car beside some player on foot nearby, for three seconds or until it is taken
                        if (c.offer && now > c.offer_until_us) c.offer = false;
                        if (!c.offer && now > c.offer_until_us + 1'000'000) {
                            for (int j = 0; j < a.clients && !c.offer; ++j) {
                                const Agent& o = agents[static_cast<size_t>((j + static_cast<int>(steps)) % a.clients)];
                                if (&o == &g || o.driver || (o.pos - g.pos).length() > 120.0f) continue;
                                c.offer = true; c.offer_pos = o.pos + Vec3{2, 0, 0}; c.offer_until_us = now + 3'000'000;
                                c.offer_gen = static_cast<uint8_t>((c.offer_gen + 1) & 15);
                            }
                        }
                        if (c.offer) {
                            OwnedEntity& e = list[n_list];
                            e.k = static_cast<uint8_t>(n_list); e.gen = c.offer_gen; e.kind = Kind::Vehicle; e.model = 0x900; e.pos = c.offer_pos;
                            n_list++;
                        }
                    }
                    c.core->send_entities(local, list, static_cast<int>(n_list));
                }
                if (c.witness && now >= c.next_look_us) { // once a frame of its game
                    c.next_look_us = now + 16'667;
                    c.core->answer_looks(local, 12, [](const LookMsg&) { return Sight::Open; });
                }
                if (c.shooter && measuring && now >= c.next_fire_us && c.core->clock_ready()) { // at the nearest player, where this client draws it
                    c.next_fire_us = now + 500'000;
                    const auto& reps = c.core->replicas();
                    float best = 80.0f * 80.0f;
                    Vec3 aim;
                    bool found = false;
                    for (uint16_t id : c.core->live()) {
                        if (is_entity(id) || local - reps[id].updated_local_us > 1'000'000) continue;
                        Vec3 p = c.core->render_pos(reps[id], local);
                        float d2 = (p - g.pos).length2();
                        if (d2 < best && d2 > 1.0f) { best = d2; aim = p; found = true; }
                    }
                    if (found) { c.core->send_fire(local, g.pos, aim - g.pos); c.shots++; }
                }
                // Leaving and joining again: the session ends, and a second later a new one starts from the same address.
                if (churn_per_step > 0 && measuring && now + 8'000'000 < end && uni(rng) < churn_per_step) {
                    index_of_id[c.core->id()] = -1;
                    c.core->disconnect();
                    make_core(i);
                    hook_records(i);
                    c.connect_at_us = now + 1'000'000;
                    churns++;
                }
            } else if (c.connect_at_us > start + static_cast<uint64_t>(a.clients) * 5000 && now > c.connect_at_us + 5'000'000 && !c.was_connected) {
                c.was_connected = true; // counted once
                rejoin_failed++;
            }
            flush();
        }

        if (measuring) { // what a client draws against the truth right now: each about 60 times a second, a sixteenth of them every step (all in one step would make that step late)
            for (int i = static_cast<int>(steps % 16); i < a.clients; i += 16) {
                SimClient& c = *clients[static_cast<size_t>(i)];
                if (!c.core->connected() || !c.core->clock_ready() || now < c.measure_from_us) continue;
                uint64_t local = c.local(now);
                const auto& reps = c.core->replicas();
                std::fill(shown.begin(), shown.end(), 0);
                const double off = static_cast<double>(static_cast<int64_t>(c.core->server_time(local)) - static_cast<int64_t>(now)) * 1e-6;
                clock_err.add(std::fabs(off));
                clock_sum += a.mirror && (i & 1) ? -off : off;
                for (uint16_t id : c.core->live()) {
                    const Replica& r = reps[id];
                    const bool stale = local - r.updated_local_us > 1'000'000;
                    if (is_entity(id)) { // someone's street pedestrian
                        if (!r.has_meta || r.meta.owner == kNoLink) continue;
                        int oi = index_of_id[r.meta.owner];
                        size_t k = r.meta.k;
                        if (oi < 0 || now < clients[static_cast<size_t>(oi)]->measure_from_us || k >= clients[static_cast<size_t>(oi)]->npcs.size()) continue;
                        const Agent& n = clients[static_cast<size_t>(oi)]->npcs[k];
                        if (r.sample.pos.x == 0 && r.sample.pos.y == 0) continue;
                        if (stale) { npc_stale++; continue; }
                        float e = (c.core->render_pos(r, local) - n.pos).length();
                        if (e < 30.0f) err_npc.add(e);
                        else npc_far++; // most are one just removed and made again elsewhere: counted, and shown
                        continue;
                    }
                    int ti = index_of_id[id];
                    if (ti < 0 || ti == i || now < clients[static_cast<size_t>(ti)]->measure_from_us) continue;
                    const Agent& g = agents[static_cast<size_t>(ti)];
                    // Only players the server still replicates to this client (interest radius 400 m, with a margin).
                    if ((g.pos - agents[static_cast<size_t>(i)].pos).length() > 380.0f) continue;
                    shown[static_cast<size_t>(ti)] = 1;
                    pairs++;
                    if (stale) { stale_pairs++; continue; }
                    if (g.speed > 0.5f) {
                        moving_looks++;
                        if (static_cast<double>(static_cast<int64_t>(c.core->server_time(local)) - static_cast<int64_t>(r.sample.t_us)) * 1e-6 > static_cast<double>(c.core->horizon_of(r))) underruns++;
                    }
                    double e = (c.core->render_pos(r, local) - g.pos).length();
                    (g.driver ? err_drive : err_walk).add(e);
                }
                // Well inside the radius, connected, measured, and not shown at all: missing.
                for (int j = 0; j < a.clients; ++j) {
                    const SimClient& o = *clients[static_cast<size_t>(j)];
                    if (j == i || shown[static_cast<size_t>(j)] || !o.core->connected() || now < o.measure_from_us) continue;
                    if ((agents[static_cast<size_t>(j)].pos - agents[static_cast<size_t>(i)].pos).length() > 350.0f) continue;
                    pairs++; missing_pairs++;
                }
            }
        }
    }

    int connected = 0, rejoining = 0;
    double rtt_sum = 0;
    const double rss_end = rss_mb();
    const uint64_t at_end = now_us();
    for (auto& c : clients) {
        shots_sent += c->shots; shot_hits += c->hits;
        if (!c->core->connected() && at_end < c->connect_at_us + 5'000'000) rejoining++; // left a moment ago: not a failure
        if (c->core->connected()) { connected++; rtt_sum += c->core->rtt_ms(); }
        c->core->disconnect();
        while (!c->out.empty()) { c->sock.send(c->out.top().data.data(), c->out.top().data.size(), server_addr); c->out.pop(); }
    }
    ServerStats ss;
    if (server) {
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        stop = true;
        server_thread.join();
        if (flood.joinable()) flood.join();
        ss = server->stats();
    }
    // Only the measured part of the run counts for tick times.
    // Counted from the end: a server that skipped ticks while everyone was joining has fewer
    // warm-up entries than warm-up seconds times the rate, and skipping that many from the
    // front would throw measured ticks away instead.
    std::vector<uint32_t> ticks;
    size_t keep = std::min(ss.tick_us.size(), static_cast<size_t>(a.duration) * static_cast<size_t>(a.tick_rate));
    ticks.assign(ss.tick_us.end() - static_cast<long>(keep), ss.tick_us.end());
    const uint32_t period_us = static_cast<uint32_t>(1'000'000 / std::max(a.tick_rate, 1));
    const size_t over = static_cast<size_t>(std::count_if(ticks.begin(), ticks.end(), [&](uint32_t w) { return w > period_us; }));
    const double over_pct = ticks.empty() ? 0.0 : 100.0 * static_cast<double>(over) / static_cast<double>(ticks.size());
    std::sort(ticks.begin(), ticks.end());
    auto tp = [&](double p) { return ticks.empty() ? 0.0 : ticks[static_cast<size_t>(p * static_cast<double>(ticks.size() - 1))] / 1000.0; };
    double secs = static_cast<double>(a.warmup + a.duration);
    double kbps = ss.pkts_out ? (static_cast<double>(ss.bytes_out + ss.pkts_out * 28) * 8 / 1000.0) / secs / std::max(connected, 1) : 0; // +28: UDP/IPv4 headers
    double late_pct = steps ? 100.0 * static_cast<double>(late_steps) / static_cast<double>(steps) : 0;

    std::printf("scenario %s, %d clients (%d connected), rtt %.0f ms, jitter %.1f ms, loss %.2f%%%s, predict %s, %d s after %d s warm-up\n",
                a.scenario.c_str(), a.clients, connected, a.rtt_ms, a.jitter_ms, a.loss_pct,
                a.burst_ms > 0 ? (" in bursts of " + std::to_string(static_cast<int>(a.burst_ms)) + " ms").c_str() : "", a.predict.c_str(), a.duration, a.warmup);
    if (server) {
        std::printf("server tick ms      p50 %.3f  p99 %.3f  p99.9 %.3f  max %.3f   late ticks %llu of %llu (whole run); measured ticks over their period %.2f%%\n", tp(0.5), tp(0.99), tp(0.999), tp(1.0),
                    static_cast<unsigned long long>(ss.late_ticks), static_cast<unsigned long long>(ss.ticks), over_pct);
        { const double n = static_cast<double>(std::max<uint64_t>(ss.ticks, 1)) * 1000.0;
          std::printf("tick phases ms/tick  packets in %.3f  grid %.3f  replicate %.3f  shots+reliable %.3f  flush %.3f\n", static_cast<double>(ss.phase_us[0]) / n, static_cast<double>(ss.phase_us[1]) / n, static_cast<double>(ss.phase_us[2]) / n, static_cast<double>(ss.phase_us[3]) / n, static_cast<double>(ss.phase_us[4]) / n); }
        std::printf("server upload       %.1f kbit/s per client, %.2f Mbit/s in total; refused moves %llu, bad packets %llu\n", kbps, kbps * connected / 1000.0,
                    static_cast<unsigned long long>(ss.violations), static_cast<unsigned long long>(ss.bad_packets));
        std::printf("entity updates      %llu sent, %llu skipped as predictable (%.0f%%)\n", static_cast<unsigned long long>(ss.records),
                    static_cast<unsigned long long>(ss.suppressed),
                    ss.records + ss.suppressed ? 100.0 * static_cast<double>(ss.suppressed) / static_cast<double>(ss.records + ss.suppressed) : 0.0);
    }
    if (!a.scripts.empty())
        std::printf("scripts             %.3f ms a tick on average, longest turn %.2f ms; %llu ticks left events for later, %llu events dropped\n",
                    static_cast<double>(ss.script_us) / static_cast<double>(std::max<uint64_t>(ss.ticks, 1)) / 1000.0, static_cast<double>(ss.script_max_us) / 1000.0,
                    static_cast<unsigned long long>(ss.script_behind), static_cast<unsigned long long>(ss.shed_script));
    if (a.flood)
        std::printf("noise               %llu packets from a stranger, %llu thrown away unopened\n", static_cast<unsigned long long>(flooded.load()), static_cast<unsigned long long>(ss.flood_drops));
    std::printf("delay               %.1f ms up, %.1f ms down%s\n", a.up_ms, a.down_ms, a.mirror ? ", the other way round for every second player" : "");
    std::printf("measured rtt        %.1f ms mean over clients\n", connected ? rtt_sum / connected : 0.0);
    std::printf("state age at arrival ms  p50 %.1f  p95 %.1f  p99 %.1f\n", age.pct(0.5) * 1e3, age.pct(0.95) * 1e3, age.pct(0.99) * 1e3);
    std::printf("near-player update gap ms  p50 %.1f  p95 %.1f  p99 %.1f\n", near_gap.pct(0.5) * 1e3, near_gap.pct(0.95) * 1e3, near_gap.pct(0.99) * 1e3);
    std::printf("position error, on foot  cm  p50 %.1f  p95 %.1f  p99 %.1f  p99.9 %.1f  (%llu samples)\n", err_walk.pct(0.5) * 100, err_walk.pct(0.95) * 100,
                err_walk.pct(0.99) * 100, err_walk.pct(0.999) * 100, static_cast<unsigned long long>(err_walk.n));
    std::printf("position error, driving  cm  p50 %.1f  p95 %.1f  p99 %.1f  p99.9 %.1f  (%llu samples)\n", err_drive.pct(0.5) * 100, err_drive.pct(0.95) * 100,
                err_drive.pct(0.99) * 100, err_drive.pct(0.999) * 100, static_cast<unsigned long long>(err_drive.n));
    if (a.npcs > 0)
        std::printf("position error, street   cm  p50 %.1f  p95 %.1f  p99 %.1f  (%llu samples; %d shared at the peak, %llu updates sent)\n", err_npc.pct(0.5) * 100,
                    err_npc.pct(0.95) * 100, err_npc.pct(0.99) * 100, static_cast<unsigned long long>(err_npc.n), ss.peak_entities,
                    static_cast<unsigned long long>(ss.entity_records));
    if (a.shooters_pct > 0)
        std::printf("shots               %llu fired at where the target was drawn, %llu hit (%.1f%%); the server judged %llu\n", static_cast<unsigned long long>(shots_sent),
                    static_cast<unsigned long long>(shot_hits), shots_sent ? 100.0 * static_cast<double>(shot_hits) / static_cast<double>(shots_sent) : 0.0,
                    static_cast<unsigned long long>(ss.shots));
    std::sort(ss.wall_us.begin(), ss.wall_us.end());
    const auto verdict = [&](double p) { return ss.wall_us.empty() ? 0.0 : ss.wall_us[static_cast<size_t>(p * static_cast<double>(ss.wall_us.size() - 1))] / 1000.0; };
    const double unseen_pct = ss.walls_asked ? 100.0 * static_cast<double>(ss.walls_unseen) / static_cast<double>(ss.walls_asked) : 0.0;
    if (a.witness_pct > 0)
        std::printf("walls               %llu hits asked about, verdict after ms p50 %.0f  p99 %.0f  max %.0f; %llu questions sent, %llu waited for room, %llu never answered; %.1f%% of the hits judged without any answer\n",
                    static_cast<unsigned long long>(ss.walls_asked), verdict(0.5), verdict(0.99), verdict(1.0), static_cast<unsigned long long>(ss.looks_sent),
                    static_cast<unsigned long long>(ss.looks_held), static_cast<unsigned long long>(ss.looks_unanswered), unseen_pct);
    // A hit nobody was asked about counted at once. Out of reach of any game that could tell, that is all there
    // is; because those near had been asked too much, or too many waited, it is the server falling short.
    const uint64_t short_of = ss.walls_busy + ss.walls_full, all_hits = ss.walls_asked + ss.walls_alone + ss.walls_near + short_of;
    const double short_pct = all_hits ? 100.0 * static_cast<double>(short_of) / static_cast<double>(all_hits) : 0.0;
    if (a.witness_pct > 0)
        std::printf("walls not asked     of %llu hits: %llu with no game near that can tell, %llu point blank, %llu because those near were asked too much, %llu because too many waited\n",
                    static_cast<unsigned long long>(all_hits), static_cast<unsigned long long>(ss.walls_alone), static_cast<unsigned long long>(ss.walls_near),
                    static_cast<unsigned long long>(ss.walls_busy), static_cast<unsigned long long>(ss.walls_full));
    if (a.churn_pct > 0)
        std::printf("leave and rejoin    %llu times, back in after ms p50 %.0f  p99 %.0f, %llu not back within 5 s\n", static_cast<unsigned long long>(churns),
                    rejoin.pct(0.5) * 1e3, rejoin.pct(0.99) * 1e3, static_cast<unsigned long long>(rejoin_failed));
    std::printf("memory              %.1f MB at the start of the measurement, %.1f MB at the end (%+.1f MB), server and all clients\n", rss_start, rss_end, rss_end - rss_start);
    std::printf("load generator      %.2f%% of steps over 1 ms late; while measuring %.1f ms late at p99, %.1f ms at p99.9\n", late_pct, late_by.pct(0.99) * 1e3, late_by.pct(0.999) * 1e3);
    const double coverage = pairs ? 100.0 * static_cast<double>(pairs - stale_pairs - missing_pairs) / static_cast<double>(pairs) : 0.0;
    std::printf("coverage            %.2f%% of %llu in-range looks drawn fresh; %llu stale (no update for 1 s), %llu not shown at all\n", coverage,
                static_cast<unsigned long long>(pairs), static_cast<unsigned long long>(stale_pairs), static_cast<unsigned long long>(missing_pairs));
    const double pair_min = static_cast<double>(pairs) * 0.016 / 60.0; // a look every 16 ms
    const double per_min = pair_min > 0 ? static_cast<double>(corrections) / pair_min : 0.0, under_pct = moving_looks ? 100.0 * static_cast<double>(underruns) / static_cast<double>(moving_looks) : 0.0;
    std::printf("corrections         %.2f over 0.5 m per player watched per minute (%llu)\n", per_min, static_cast<unsigned long long>(corrections));
    std::printf("underruns           %.2f%% of %llu looks at a moving player were past what its newest sample foresees\n", under_pct, static_cast<unsigned long long>(moving_looks));
    const double clock_mean = clock_err.n ? clock_sum / static_cast<double>(clock_err.n) * 1e3 : 0.0;
    std::printf("clock error ms      p50 %.2f  p95 %.2f  p99 %.2f  (%+.2f on average; the two ways' difference explains %+.2f)\n", clock_err.pct(0.5) * 1e3, clock_err.pct(0.95) * 1e3, clock_err.pct(0.99) * 1e3,
                clock_mean, (a.down_ms - a.up_ms) / -2.0);
    if (a.carjack)
        std::printf("car hand-over ms    p50 %.0f  p95 %.0f  p99 %.0f  (%llu given, %llu not within 2 s, %llu went to another player who reached for the same car)\n", handover.pct(0.5) * 1e3, handover.pct(0.95) * 1e3, handover.pct(0.99) * 1e3,
                    static_cast<unsigned long long>(handover.n), static_cast<unsigned long long>(handover_failed), static_cast<unsigned long long>(handover_beaten));
    if (a.npcs > 0)
        std::printf("street left out     %llu looks over 30 m off (mostly ones made again elsewhere), %llu stale\n", static_cast<unsigned long long>(npc_far),
                    static_cast<unsigned long long>(npc_stale));

    // A target with nothing measured is not met: 1 client, or replication that never shows anyone,
    // must not pass. The kinds of player the scenario has are the ones that must be measured.
    bool walkers = false, drivers = false;
    for (const Agent& g : agents) (g.driver ? drivers : walkers) = true;
    constexpr uint64_t kMinSamples = 200;
    // What counts is how late, not how often: a step a few ms late makes what is measured that much
    // older, and no more; the numbers mean something as long as that is small against the round trip.
    bool gen_ok = a.clients >= 2 && late_by.n && late_by.pct(0.99) <= 0.003 && late_by.pct(0.999) <= 0.010 && connected + rejoining == a.clients && rejoin_failed == 0;
    bool tick_ok = !server || (!ticks.empty() && tp(0.99) <= 8.0 && over_pct <= 1.0);
    bool cover_ok = pairs >= kMinSamples && coverage >= 99.0;
    bool walk_ok = !walkers || (err_walk.n >= kMinSamples && err_walk.pct(0.95) <= 0.15);
    bool drive_ok = !drivers || (err_drive.n >= kMinSamples && err_drive.pct(0.95) <= 0.50);
    // What was asked for must have happened: shots judged and most of them hits, other games' street seen, thrown things heard of.
    const double hit_pct = shots_sent ? 100.0 * static_cast<double>(shot_hits) / static_cast<double>(shots_sent) : 0.0;
    uint64_t ends_seen = 0;
    for (const auto& c : clients) ends_seen += c->ends_seen;
    const bool shots_ok = a.shooters_pct <= 0 || (shots_sent >= 20 && hit_pct >= 80.0);
    const bool street_ok = a.npcs <= 0 || (err_npc.n >= kMinSamples && err_npc.pct(0.95) <= 0.30);
    // Most hits have someone near who answers, within a round trip, a frame of its game and two of ours.
    const double verdict_ms = a.rtt_ms + 3 * a.jitter_ms + 80.0;
    const bool walls_ok = a.witness_pct <= 0 || !server || (ss.walls_asked >= 20 && unseen_pct <= 1.0 && short_pct <= 1.0 && verdict(0.99) <= verdict_ms);
    if (a.witness_pct > 0 && server) std::printf("targets: wall verdicts p99<=%.0f ms, unanswered<=1%%, went round<=1%% %s\n", verdict_ms, walls_ok ? "pass" : "FAIL");
    const bool busy_ok = !a.busy || ends_seen > 0;
    bool hand_ok = true;
    if (a.carjack) { // none tried is not "none failed"
        const uint64_t tried = handover.n + handover_failed;
        const double given = tried ? 100.0 * static_cast<double>(handover.n) / static_cast<double>(tried) : 0.0, limit = 250.0 + a.rtt_ms + 3 * a.jitter_ms;
        hand_ok = tried >= 20 && given >= 99.0 && handover.pct(0.95) * 1e3 <= limit;
        std::printf("car hand-overs      %llu tried (20 at least), %.1f%% given (99%%), p95 %.0f ms (%.0f): %s%s\n", static_cast<unsigned long long>(tried), given, handover.pct(0.95) * 1e3, limit,
                    hand_ok ? "pass" : "FAIL", tried < 20 ? " (too few players near each other: --scenario crowd, more clients, or longer)" : "");
    }
    std::printf("targets: generator %s, tick p99<=8ms %s, coverage>=99%% %s, on-foot p95<=15cm %s, driving p95<=50cm %s\n", gen_ok ? "ok" : "INVALID RUN",
                !server ? "n/a" : tick_ok ? "pass" : "FAIL", cover_ok ? "pass" : "FAIL", walk_ok ? (walkers ? "pass" : "n/a") : "FAIL", drive_ok ? (drivers ? "pass" : "n/a") : "FAIL");
    std::printf("targets: shots hit>=80%% %s, street p95<=30cm %s, thrown things heard of %s\n", a.shooters_pct <= 0 ? "n/a" : shots_ok ? "pass" : "FAIL", a.npcs <= 0 ? "n/a" : street_ok ? "pass" : "FAIL",
                !a.busy ? "n/a" : busy_ok ? "pass" : "FAIL");

    if (!a.out.empty()) {
        if (FILE* f = std::fopen(a.out.c_str(), "w")) {
            std::fprintf(f,
                         "{\"scenario\":\"%s\",\"clients\":%d,\"connected\":%d,\"rtt_ms\":%.1f,\"jitter_ms\":%.1f,\"loss_pct\":%.2f,\"predict\":\"%s\",\"seed\":%llu,"
                         "\"duration_s\":%d,\"tick_ms\":{\"p50\":%.3f,\"p99\":%.3f,\"max\":%.3f},\"late_ticks\":%llu,\"kbps_per_client\":%.1f,"
                         "\"state_age_ms\":{\"p50\":%.1f,\"p95\":%.1f,\"p99\":%.1f},\"near_gap_ms\":{\"p50\":%.1f,\"p95\":%.1f,\"p99\":%.1f},"
                         "\"err_walk_cm\":{\"p50\":%.1f,\"p95\":%.1f,\"p99\":%.1f},\"err_drive_cm\":{\"p50\":%.1f,\"p95\":%.1f,\"p99\":%.1f},"
                         "\"late_steps_pct\":%.2f,\"coverage_pct\":%.2f,\"stale_pairs\":%llu,\"missing_pairs\":%llu,\"corrections_per_min\":%.3f,\"underrun_pct\":%.3f,\"clock_err_ms_p95\":%.3f,\"clock_err_ms_mean\":%.3f,\"up_ms\":%.1f,\"down_ms\":%.1f,\"mirror\":%s,\"hit_pct\":%.1f,\"handover_ms_p95\":%.1f,\"valid\":%s}\n",
                         a.scenario.c_str(), a.clients, connected, a.rtt_ms, a.jitter_ms, a.loss_pct, a.predict.c_str(), static_cast<unsigned long long>(a.seed),
                         a.duration, tp(0.5), tp(0.99), tp(1.0), static_cast<unsigned long long>(ss.late_ticks), kbps, age.pct(0.5) * 1e3, age.pct(0.95) * 1e3,
                         age.pct(0.99) * 1e3, near_gap.pct(0.5) * 1e3, near_gap.pct(0.95) * 1e3, near_gap.pct(0.99) * 1e3, err_walk.pct(0.5) * 100,
                         err_walk.pct(0.95) * 100, err_walk.pct(0.99) * 100, err_drive.pct(0.5) * 100, err_drive.pct(0.95) * 100, err_drive.pct(0.99) * 100,
                         late_pct, coverage, static_cast<unsigned long long>(stale_pairs), static_cast<unsigned long long>(missing_pairs), per_min, under_pct, clock_err.pct(0.95) * 1e3, clock_mean, a.up_ms, a.down_ms, a.mirror ? "true" : "false",
                         shots_sent ? 100.0 * static_cast<double>(shot_hits) / static_cast<double>(shots_sent) : 0.0, handover.pct(0.95) * 1e3, gen_ok ? "true" : "false");
            std::fclose(f);
        }
    }
    // 3: the load generator fell behind, the numbers mean nothing. 4: they mean something and a target was missed.
    return !gen_ok ? 3 : tick_ok && cover_ok && walk_ok && drive_ok && hand_ok && shots_ok && street_ok && busy_ok && walls_ok ? 0 : 4;
}
