// mp-server: the dedicated server.
// Usage: mp-server [--port N] [--bind IP] [--max-players N] [--tick-rate N] [--kbps N] [--radius METRES]
//                  [--password TEXT] [--key-file PATH] [--no-entities] [--authority-radius METRES]
//                  [--open-port] [--check-router] [--close-port]
//                  [--world FILE] [--ban-file FILE] [--script FILE.lua]... [--hit-damage N] [--respawn-ms N] [--max-street N]
//                  [--blast-damage N] [--blast-radius METRES] [--car-minutes N]
//                  [--host-grace S] [--script-ms N] [--walls 0|1]
// --max-street: how many street pedestrians and vehicles one player's game may share (40; about 24 for a full 100-player server).
// --car-minutes: how long a car stays where it stands after its owner has left the server (10; 0: it goes with its owner).
// --kbps: the most one player is sent (the default suits a full server; 67 is the least that works at 60 Hz).
// --host-grace: how many seconds a host may be away (a loading screen) before another takes over (20).
// --walls 0: do not ask other players' games whether a wall stopped a shot or a blast (1: asked).
// --script-ms: how long scripts may run in one tick (4); what is left over waits for the next.
// --open-port asks the home router to forward the port (NAT-PMP or UPnP) for as long as the
// server runs, and prints the address friends connect to. --check-router only looks.
// --close-port removes a forwarding that a run which died (a power cut) left on the router.
// --world keeps players' last places, the world's variables and scripts' data between runs.
// --script loads a Lua file (engine/script.hpp says what a script can do); may be given more than once.
// --version says the protocol and the sources it was built from, and nothing else happens.
// Without --bind it listens on every address, IPv4 and IPv6.
// While it runs, type commands on its terminal: help lists them (players, kick, ban, say, save...).
#include "server.hpp"
#include "build_mark.hpp"
#include "messages.hpp"
#include "portmap.hpp"
#define MP_PROTOCOL static_cast<int>(mp::kProtocol)
#ifndef MP_SOURCE
#define MP_SOURCE "unknown"
#endif
// tools/friend_pack.py reads this out of the file; --version prints it.
extern "C" constinit const mp::BuildMark mp_server_build("mp-server", MP_SOURCE);

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <utility>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <type_traits>

#include <poll.h>
#include <sys/stat.h>
#include <unistd.h>

static std::atomic<bool> g_stop{false};

// Where the record of a router forwarding is kept while it is up: ~/.local/state/mp-server/portmap-PORT.
// "" when there is no private place for it: in a shared directory another user could plant a
// record that sends our clean-up to an address of theirs, or a link that has us overwrite a file.
static std::string state_file(uint16_t port) {
    const char* x = std::getenv("XDG_STATE_HOME");
    const char* h = std::getenv("HOME");
    std::string dir = x && *x ? std::string(x) : h && *h ? std::string(h) + "/.local/state" : std::string();
    if (dir.empty()) return {};
    ::mkdir(dir.c_str(), 0700);
    dir += "/mp-server";
    ::mkdir(dir.c_str(), 0700);
    struct stat st{};
    if (::lstat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::getuid() || (st.st_mode & 022)) return {};
    return dir + "/portmap-" + std::to_string(port);
}

// A whole number in [lo, hi], or the run stops with a reason: "--port 70000" is no port 4464.
static bool number(const char* name, const char* text, long lo, long hi, long& out) {
    char* end = nullptr;
    errno = 0;
    long v = std::strtol(text, &end, 10);
    if (errno || end == text || *end || v < lo || v > hi) { std::fprintf(stderr, "%s wants a whole number from %ld to %ld, not \"%s\"\n", name, lo, hi, text); return false; }
    out = v;
    return true;
}
static bool decimal(const char* name, const char* text, double lo, double hi, float& out) {
    char* end = nullptr;
    errno = 0;
    double v = std::strtod(text, &end);
    if (errno || end == text || *end || !(v >= lo && v <= hi)) { std::fprintf(stderr, "%s wants a number from %g to %g, not \"%s\"\n", name, lo, hi, text); return false; }
    out = static_cast<float>(v);
    return true;
}

// The server's log lines are written by a thread of their own: a terminal that stands still
// (Ctrl+S, a pipe nobody reads) must not stop the game for everyone. Until start() and after
// stop() a line is written at once. The writer keeps what it needs alive itself: stuck in a
// write, it is left behind at the end.
class LogWriter {
public:
    void say(const std::string& line) {
        {
            std::lock_guard lock(s_->m);
            if (s_->on) {
                if (s_->lines.size() < 5000) s_->lines.push_back(line);
                else ++s_->lost;
                s_->cv.notify_one();
                return;
            }
        }
        std::printf("%s\n", line.c_str());
        std::fflush(stdout);
    }
    void start() {
        s_->on = true;
        std::thread([s = s_] {
            std::unique_lock lock(s->m);
            while (s->on || !s->lines.empty()) {
                if (s->lines.empty()) { s->cv.wait(lock); continue; }
                std::deque<std::string> now;
                now.swap(s->lines);
                const unsigned long long lost = std::exchange(s->lost, 0);
                lock.unlock();
                for (const std::string& l : now) std::printf("%s\n", l.c_str());
                if (lost) std::printf("(%llu lines were lost: this terminal stood still)\n", lost);
                std::fflush(stdout);
                lock.lock();
            }
            s->done = true;
            s->cv.notify_all();
        }).detach();
    }
    bool stop() { // what is left is written, for two seconds at most; false: the terminal still stands still
        std::unique_lock lock(s_->m);
        s_->on = false;
        s_->cv.notify_all();
        return s_->cv.wait_for(lock, std::chrono::seconds(2), [&] { return s_->done; });
    }

private:
    struct State { std::mutex m; std::condition_variable cv; std::deque<std::string> lines; unsigned long long lost = 0; bool on = false, done = false; };
    std::shared_ptr<State> s_ = std::make_shared<State>();
};

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--version") == 0) { std::printf("%s\n", reinterpret_cast<const char*>(&mp_server_build)); return 0; }
    mp::ServerConfig cfg;
    bool open_port = false, check_router = false, close_port = false;
    for (int i = 1; i < argc; ++i) {
        auto arg = [&](const char* name) { return std::strcmp(argv[i], name) == 0 && i + 1 < argc; };
        long v = 0;
        auto whole = [&](long lo, long hi, auto& field) { const char* n = argv[i]; if (!number(n, argv[++i], lo, hi, v)) return false; field = static_cast<std::remove_reference_t<decltype(field)>>(v); return true; };
        auto real = [&](double lo, double hi, float& field) { const char* n = argv[i]; return decimal(n, argv[++i], lo, hi, field); };
        bool good = true;
        if (arg("--port")) good = whole(0, 65535, cfg.port);
        else if (arg("--bind")) cfg.bind = argv[++i];
        else if (arg("--max-players")) good = whole(1, 1000, cfg.max_players);
        else if (arg("--tick-rate")) good = whole(10, 240, cfg.tick_rate);
        else if (arg("--kbps")) good = whole(1, 1'000'000, cfg.max_client_kbps);
        else if (arg("--radius")) good = real(1, 100'000, cfg.interest_radius);
        else if (arg("--password")) { cfg.password = argv[++i]; if (!mp::valid_password(cfg.password)) { std::fprintf(stderr, "--password: %s\n", mp::kPasswordRule); return 2; } }
        else if (arg("--key-file")) cfg.key_file = argv[++i];
        else if (arg("--authority-radius")) good = real(1, 100'000, cfg.authority_radius);
        else if (std::strcmp(argv[i], "--no-entities") == 0) cfg.entities = false;
        else if (std::strcmp(argv[i], "--open-port") == 0) open_port = true;
        else if (std::strcmp(argv[i], "--check-router") == 0) check_router = true;
        else if (std::strcmp(argv[i], "--close-port") == 0) close_port = true;
        else if (arg("--world")) cfg.world_file = argv[++i];
        else if (arg("--ban-file")) cfg.ban_file = argv[++i];
        else if (arg("--script")) cfg.scripts.push_back(argv[++i]);
        else if (arg("--hit-damage")) good = whole(0, 100, cfg.hit_damage);
        else if (arg("--blast-damage")) good = whole(0, 100, cfg.blast_damage);
        else if (arg("--blast-radius")) good = real(0, 100, cfg.blast_radius);
        else if (arg("--respawn-ms")) good = whole(0, 600'000, cfg.respawn_ms);
        else if (arg("--host-grace")) good = whole(0, 3600, cfg.host_grace_s);
        else if (arg("--walls")) { int on = 1; good = whole(0, 1, on); cfg.walls = on != 0; }
        else if (arg("--script-ms")) good = whole(1, 100, cfg.script_budget_ms);
        else if (arg("--max-street")) good = whole(0, 1000, cfg.max_street);
        else if (arg("--car-minutes")) { long m = 0; good = whole(0, 24 * 60, m); cfg.orphan_car_s = static_cast<int>(m) * 60; }
        else { std::fprintf(stderr, "unknown argument: %s\n", argv[i]); return 2; }
        if (!good) return 2;
    }
    if (check_router) { // look, change nothing
        mp::PortMapper pm;
        mp::PortMapConfig pc;
        pc.port = cfg.port; pc.map = false;
        mp::PortMapResult r = pm.open(pc);
        if (!r.ok) { std::printf("router: %s\n", r.error.c_str()); return 1; }
        std::printf("router: %s works, outside address %s%s\n", r.method.c_str(), r.external_ip.empty() ? "unknown" : r.external_ip.c_str(),
                    r.behind_carrier_nat() ? " (not a public address: the provider puts you behind its own NAT, so forwarding will not let friends in; use a VPN such as Tailscale)" : "");
        return 0;
    }
    if (close_port) {
        if (state_file(cfg.port).empty()) { std::printf("no private directory for the record of a forwarding (set HOME)\n"); return 1; }
        bool told = mp::PortMapper::cleanup(state_file(cfg.port));
        std::printf(told ? "asked the router to stop forwarding UDP port %u\n" : "no forwarding of UDP port %u is on record from an earlier run\n", cfg.port);
        return 0;
    }
    LogWriter out;
    cfg.log = [&out](const std::string& line) { out.say(line); };
    mp::Server server(cfg);
    const char* where = cfg.bind.empty() ? "every address (IPv4 and IPv6)" : cfg.bind.c_str();
    if (!server.start()) { std::fprintf(stderr, "not started: %s\n", server.error().c_str()); return 1; }
    std::signal(SIGINT, [](int) { g_stop = true; });
    std::signal(SIGTERM, [](int) { g_stop = true; });
    // What the server runs with (it keeps players and tick rate in its own bounds whatever it is given).
    std::printf("mp-server on %s, port %u, %d players max, %d Hz, protocol %d. Ctrl+C stops it.\n", where, server.port(), std::clamp(cfg.max_players, 1, 1000),
                std::clamp(cfg.tick_rate, 10, 240), MP_PROTOCOL);
    std::printf("server key %s%s\n", server.public_key().c_str(), cfg.key_file.empty() ? " (new every start; --key-file keeps it)" : "");
    std::printf("%s\n", cfg.password.empty() ? "no password: anyone who can reach the port can join" : "password required");
    if (!cfg.world_file.empty()) std::printf("the world is kept in %s\n", cfg.world_file.c_str());
    for (const std::string& sc : cfg.scripts) std::printf("script %s loaded\n", sc.c_str());
    mp::PortMapper pm;
    std::thread renew;
    if (open_port && state_file(server.port()).empty()) {
        std::printf("not asking the router to forward the port: there is no private directory to keep its record in (set HOME)\n");
        open_port = false;
    }
    if (open_port) {
        mp::PortMapConfig pc;
        pc.port = server.port();
        pc.state_file = state_file(pc.port);
        if (mp::PortMapper::cleanup(pc.state_file)) std::printf("removed the forwarding an earlier run left on the router\n");
        mp::PortMapResult r = pm.open(pc);
        if (!r.ok) std::printf("could not open the port on the router: %s. Forward UDP port %u by hand, or use a VPN such as Tailscale.\n", r.error.c_str(), server.port());
        else if (r.behind_carrier_nat()) std::printf("the router forwards the port (%s), but its own address %s is not public: the provider puts you behind its NAT. Friends cannot connect this way; use a VPN such as Tailscale.\n", r.method.c_str(), r.external_ip.c_str());
        else std::printf("the router forwards UDP port %u to this machine (%s). Friends connect to %s:%u\n", r.external_port, r.method.c_str(), r.external_ip.empty() ? "<your public IP>" : r.external_ip.c_str(), r.external_port);
        // Again at half of what the router granted (it may give less than the hour asked for),
        // and every 20 minutes for a lasting one; a failure is said and tried again in a minute.
        const int every = r.lease_s > 0 ? std::clamp(r.lease_s / 2, 30, 1200) : 1200;
        if (r.ok) renew = std::thread([&pm, every] {
            for (int s = 0, next = every; !g_stop; ++s) {
                std::this_thread::sleep_for(std::chrono::seconds(1));
                if (s + 1 < next) continue;
                const bool ok = pm.renew();
                if (!ok) { std::printf("the router did not renew the forwarding; trying again in a minute\n"); std::fflush(stdout); }
                next = s + 1 + (ok ? every : 60);
            }
        });
    }
    std::fflush(stdout);
    // The console: lines typed at the terminal are admin commands. (After the forwarding:
    // its watcher process must be made while this one still has a single thread.)
    // Only while this process has the terminal: a server started with & that read from it would be
    // stopped by the system (SIGTTIN) the first time someone types.
    std::signal(SIGTTIN, SIG_IGN);
    std::thread console([&server] {
        std::string pending; // read straight from the descriptor: a buffered reader would sit on lines poll cannot see
        while (!g_stop) {
            if (::isatty(0) && ::tcgetpgrp(0) != ::getpgrp()) { std::this_thread::sleep_for(std::chrono::milliseconds(500)); continue; } // in the background for now
            pollfd p{0, POLLIN, 0};
            int r = ::poll(&p, 1, 200);
            if (r < 0 && errno != EINTR) return;
            if (r <= 0) continue;
            char b[1024];
            ssize_t n = ::read(0, b, sizeof b);
            if (n < 0 && (errno == EIO || errno == EINTR || errno == EAGAIN)) { std::this_thread::sleep_for(std::chrono::milliseconds(200)); continue; } // put in the background meanwhile
            if (n <= 0) return; // no terminal, or it closed: the server runs on
            pending.append(b, static_cast<size_t>(n));
            for (size_t nl; (nl = pending.find('\n')) != std::string::npos;) {
                std::string line = pending.substr(0, nl);
                pending.erase(0, nl + 1);
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line == "quit" || line == "stop") { g_stop = true; return; }
                server.command(line);
            }
            if (pending.size() > 4096) pending.clear();
        }
    });
    out.start();
    server.run(g_stop);
    const bool heard = out.stop();
    console.join();
    if (renew.joinable()) renew.join();
    pm.close(); // the forwarding goes when the server does
    if (!heard) ::_exit(0); // (the world is saved, run() saw to that; another line would wait for the terminal for ever)
    const mp::ServerStats& s = server.stats();
    auto t = s.tick_us;
    std::sort(t.begin(), t.end());
    auto pct = [&](double p) { return t.empty() ? 0.0 : t[static_cast<size_t>(p * static_cast<double>(t.size() - 1))] / 1000.0; };
    std::printf("ticks %llu (late %llu), tick ms p50 %.3f p99 %.3f max %.3f, peak players %d, packets in %llu out %llu, bad %llu, wrong password %llu, refused moves %llu, updates sent %llu skipped %llu, shots %llu hits %llu, address changes %llu, other-version packets %llu, peak shared entities %d, deaths %llu, kicked %llu\n",
                static_cast<unsigned long long>(s.ticks), static_cast<unsigned long long>(s.late_ticks), pct(0.5), pct(0.99), pct(1.0), s.peak_players,
                static_cast<unsigned long long>(s.pkts_in), static_cast<unsigned long long>(s.pkts_out), static_cast<unsigned long long>(s.bad_packets),
                static_cast<unsigned long long>(s.bad_auth), static_cast<unsigned long long>(s.violations), static_cast<unsigned long long>(s.records),
                static_cast<unsigned long long>(s.suppressed), static_cast<unsigned long long>(s.shots), static_cast<unsigned long long>(s.hits),
                static_cast<unsigned long long>(s.migrations), static_cast<unsigned long long>(s.wrong_version), s.peak_entities,
                static_cast<unsigned long long>(s.deaths), static_cast<unsigned long long>(s.kicks));
    return 0;
}
