// Asks the home router to forward a UDP port to this machine, so friends on the internet
// can reach a server behind it without anyone opening the router's settings page.
// Two standard ways are tried: NAT-PMP (RFC 6886) and UPnP IGD (AddPortMapping).
// Linux only; nothing in the engine depends on it.
#pragma once
#include <cstdint>
#include <string>

namespace mp {

struct PortMapConfig {
    uint16_t port = 30120;
    int lease_s = 3600;      // asked for; renew() before it runs out
    bool map = true;         // false: only look (which way works, the outside address)
    // For tests: where to look instead of the real router.
    std::string pmp_target;  // "IP:PORT" (default: the default gateway, port 5351)
    std::string ssdp_target; // "IP:PORT" (default: 239.255.255.250:1900)
    int wait_ms = 1500;      // per question
    // A forwarding must not outlive the server. Two nets under close():
    bool guard = true;       // a small watcher process removes it if this process dies without close() (a crash, kill -9)
    std::string state_file;  // written while it is up; cleanup() removes what a dead run left (a power cut)
};

struct PortMapResult {
    bool ok = false;         // the port is forwarded (or, with map = false, a way was found)
    std::string method;      // "NAT-PMP" or "UPnP"
    std::string external_ip; // the address friends use, when the router told us
    uint16_t external_port = 0;
    int lease_s = 0;         // how long the router keeps it (0: until it is removed); renew() well before that
    std::string error;       // when !ok: what was tried
    bool behind_carrier_nat() const; // the router's own address is not a public one: forwarding will not help
};

class PortMapper {
public:
    PortMapResult open(const PortMapConfig& cfg);
    bool renew();  // the same request again
    void close();  // removes the forwarding
    ~PortMapper() { close(); }
    // Removes the forwarding a run that never reached close() recorded in `state_file`.
    // True when there was one and the router was told.
    static bool cleanup(const std::string& state_file, int wait_ms = 1500);
private:
    PortMapConfig cfg_;
    PortMapResult res_;
    std::string control_url_, service_, local_ip_, gateway_;
    bool pmp(int lease_s, bool want_map);
    bool upnp_find();
    bool upnp_map(int lease_s);
    void remove();
    void start_guard();
    void write_state() const;
    int guard_fd_ = -1, guard_pid_ = -1;
};

} // namespace mp
