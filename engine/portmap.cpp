#include "portmap.hpp"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <csignal>

#include <cstdio>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <sstream>

namespace mp {
namespace {

struct Fd {
    int fd = -1;
    ~Fd() { if (fd >= 0) ::close(fd); }
};

bool split_endpoint(const std::string& s, std::string& host, uint16_t& port) {
    auto c = s.rfind(':');
    if (c == std::string::npos) return false;
    host = s.substr(0, c);
    port = static_cast<uint16_t>(std::atoi(s.c_str() + c + 1));
    return port != 0;
}

bool v4(const std::string& host, uint16_t port, sockaddr_in& out) {
    out = sockaddr_in{};
    out.sin_family = AF_INET;
    out.sin_port = htons(port);
    return inet_pton(AF_INET, host.c_str(), &out.sin_addr) == 1;
}

// The IPv4 default gateway, from the kernel's routing table.
std::string default_gateway() {
    std::ifstream f("/proc/net/route");
    std::string line;
    std::getline(f, line);
    while (std::getline(f, line)) {
        std::istringstream is(line);
        std::string iface, dest, gw;
        unsigned flags = 0;
        is >> iface >> dest >> gw >> std::hex >> flags;
        if (dest != "00000000" || !(flags & 2)) continue;
        in_addr a;
        a.s_addr = static_cast<in_addr_t>(std::stoul(gw, nullptr, 16)); // already in network order as the kernel prints it
        char b[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &a, b, sizeof b)) return b;
    }
    return {};
}

// This machine's address on the way to `to`.
std::string local_ip_towards(const sockaddr_in& to) {
    Fd s{::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)};
    sockaddr_in me{};
    socklen_t len = sizeof me;
    if (s.fd < 0 || ::connect(s.fd, reinterpret_cast<const sockaddr*>(&to), sizeof to) != 0 || ::getsockname(s.fd, reinterpret_cast<sockaddr*>(&me), &len) != 0) return {};
    char b[INET_ADDRSTRLEN];
    return inet_ntop(AF_INET, &me.sin_addr, b, sizeof b) ? b : std::string{};
}

bool wait_readable(int fd, int ms) {
    pollfd p{fd, POLLIN, 0};
    return ::poll(&p, 1, ms) > 0 && (p.revents & POLLIN);
}

int64_t clock_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

// One HTTP request over a new connection; the whole answer (headers and body), "" on failure.
// All of it within a few times `wait_ms`: a device that answers a byte at a time is cut off.
std::string http(const std::string& host, uint16_t port, const std::string& request, int wait_ms) {
    const int64_t deadline = clock_ms() + 3 * static_cast<int64_t>(wait_ms);
    sockaddr_in to;
    if (!v4(host, port, to)) return {};
    Fd s{::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0)};
    if (s.fd < 0) return {};
    timeval tv{wait_ms / 1000, (wait_ms % 1000) * 1000};
    ::setsockopt(s.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    ::setsockopt(s.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    if (::connect(s.fd, reinterpret_cast<const sockaddr*>(&to), sizeof to) != 0) return {};
    for (size_t done = 0; done < request.size();) {
        ssize_t n = ::send(s.fd, request.data() + done, request.size() - done, MSG_NOSIGNAL);
        if (n <= 0) return {};
        done += static_cast<size_t>(n);
    }
    std::string out;
    char b[4096];
    while (out.size() < 512 * 1024) {
        const int64_t left = deadline - clock_ms();
        if (left <= 0 || !wait_readable(s.fd, static_cast<int>(left))) break;
        ssize_t n = ::recv(s.fd, b, sizeof b, 0);
        if (n <= 0) break;
        out.append(b, static_cast<size_t>(n));
    }
    return out;
}

// "http://host:port/path" in pieces.
bool split_url(const std::string& url, std::string& host, uint16_t& port, std::string& path) {
    if (url.compare(0, 7, "http://") != 0) return false;
    auto slash = url.find('/', 7);
    std::string hp = url.substr(7, slash == std::string::npos ? std::string::npos : slash - 7);
    path = slash == std::string::npos ? "/" : url.substr(slash);
    auto c = hp.rfind(':');
    host = c == std::string::npos ? hp : hp.substr(0, c);
    port = c == std::string::npos ? 80 : static_cast<uint16_t>(std::atoi(hp.c_str() + c + 1));
    return !host.empty() && port != 0;
}

std::string between(const std::string& s, const std::string& a, const std::string& b, size_t from = 0) {
    auto i = s.find(a, from);
    if (i == std::string::npos) return {};
    i += a.size();
    auto j = s.find(b, i);
    return j == std::string::npos ? std::string{} : s.substr(i, j - i);
}

std::string soap(const std::string& url, const std::string& service, const std::string& action, const std::string& args, int wait_ms) {
    std::string host, path;
    uint16_t port = 0;
    if (!split_url(url, host, port, path)) return {};
    std::string body = "<?xml version=\"1.0\"?>\r\n<s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\">"
                       "<s:Body><u:" + action + " xmlns:u=\"" + service + "\">" + args + "</u:" + action + "></s:Body></s:Envelope>\r\n";
    std::string req = "POST " + path + " HTTP/1.1\r\nHost: " + host + ":" + std::to_string(port) + "\r\nContent-Type: text/xml; charset=\"utf-8\"\r\nSOAPAction: \"" + service + "#" + action +
                      "\"\r\nConnection: close\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    return http(host, port, req, wait_ms);
}

bool http_ok(const std::string& answer) { return answer.compare(0, 9, "HTTP/1.1 ") == 0 ? answer.compare(9, 3, "200") == 0 : answer.compare(0, 9, "HTTP/1.0 ") == 0 && answer.compare(9, 3, "200") == 0; }

} // namespace

bool PortMapResult::behind_carrier_nat() const {
    in_addr a;
    if (external_ip.empty() || inet_pton(AF_INET, external_ip.c_str(), &a) != 1) return false;
    uint32_t ip = ntohl(a.s_addr);
    return (ip >> 24) == 10 || (ip >> 20) == 0xAC1 || (ip >> 16) == 0xC0A8 || (ip >> 22) == (100u << 2 | 1) || (ip >> 24) == 0 || (ip >> 24) == 127;
}

// NAT-PMP: two tiny UDP questions to the gateway. Sets the outside address and, with
// want_map, the forwarding (lease 0 removes it).
bool PortMapper::pmp(int lease_s, bool want_map) {
    std::string host = gateway_;
    uint16_t port = 5351;
    if (!cfg_.pmp_target.empty() && !split_endpoint(cfg_.pmp_target, host, port)) return false;
    sockaddr_in to;
    if (host.empty() || !v4(host, port, to)) return false;
    Fd s{::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)};
    if (s.fd < 0 || ::connect(s.fd, reinterpret_cast<const sockaddr*>(&to), sizeof to) != 0) return false;
    auto ask = [&](const uint8_t* q, size_t qn, uint8_t* a, size_t an, uint8_t op) {
        for (int wait = cfg_.wait_ms / 6, tries = 0, stray = 0; tries < 3; ++tries, wait *= 2) { // the RFC's doubling waits, shortened
            if (::send(s.fd, q, qn, 0) < 0) return false;
            if (!wait_readable(s.fd, wait)) continue;
            ssize_t n = ::recv(s.fd, a, an, 0);
            if (n == static_cast<ssize_t>(an) && a[0] == 0 && a[1] == static_cast<uint8_t>(128 + op) && a[2] == 0 && a[3] == 0) return true;
            if (n >= 4 && a[1] != static_cast<uint8_t>(128 + op) && ++stray <= 8) { --tries; wait /= 2; continue; } // a late answer to an earlier question: not ours
            if (n >= 4) return false; // an answer, and it is a refusal
        }
        return false;
    };
    uint8_t q0[2] = {0, 0}, a0[12];
    if (!ask(q0, 2, a0, 12, 0)) return false;
    char ip[INET_ADDRSTRLEN];
    if (inet_ntop(AF_INET, a0 + 8, ip, sizeof ip)) res_.external_ip = ip;
    if (!want_map) return true;
    uint8_t q[12] = {0, 1, 0, 0}, a[16];
    q[4] = static_cast<uint8_t>(cfg_.port >> 8); q[5] = static_cast<uint8_t>(cfg_.port);
    q[6] = q[4]; q[7] = q[5];
    uint32_t lease = htonl(static_cast<uint32_t>(lease_s));
    std::memcpy(q + 8, &lease, 4);
    if (!ask(q, 12, a, 16, 1)) return false;
    res_.external_port = static_cast<uint16_t>(a[10] << 8 | a[11]);
    uint32_t granted;
    std::memcpy(&granted, a + 12, 4);
    res_.lease_s = static_cast<int>(std::min<uint32_t>(ntohl(granted), 1u << 30)); // the router may give less than asked
    return true;
}

// UPnP: find the router by multicast, read its description, pick the service that maps ports.
bool PortMapper::upnp_find() {
    std::string host = "239.255.255.250";
    uint16_t port = 1900;
    if (!cfg_.ssdp_target.empty() && !split_endpoint(cfg_.ssdp_target, host, port)) return false;
    sockaddr_in to;
    if (!v4(host, port, to)) return false;
    Fd s{::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0)};
    if (s.fd < 0) return false;
    static const char* kinds[] = {"urn:schemas-upnp-org:device:InternetGatewayDevice:1", "urn:schemas-upnp-org:device:InternetGatewayDevice:2"};
    for (const char* st : kinds) {
        std::string q = std::string("M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: \"ssdp:discover\"\r\nMX: 1\r\nST: ") + st + "\r\n\r\n";
        ::sendto(s.fd, q.data(), q.size(), 0, reinterpret_cast<const sockaddr*>(&to), sizeof to);
        // And straight to the gateway: a firewall on this machine lets the answer to that one
        // in, while the answer to a multicast question looks unasked-for and is dropped.
        sockaddr_in gw;
        if (cfg_.ssdp_target.empty() && !gateway_.empty() && v4(gateway_, 1900, gw)) ::sendto(s.fd, q.data(), q.size(), 0, reinterpret_cast<const sockaddr*>(&gw), sizeof gw);
    }
    // Only the router answers: anyone else on the network could send us to a "router" of
    // its own that says yes to everything and names a false outside address.
    const std::string router = cfg_.ssdp_target.empty() ? gateway_ : host;
    if (router.empty()) return false;
    std::string location;
    for (int waited = 0; waited < cfg_.wait_ms && location.empty(); waited += 100) {
        if (!wait_readable(s.fd, 100)) continue;
        char b[2048];
        sockaddr_in from{};
        socklen_t fl = sizeof from;
        ssize_t n = ::recvfrom(s.fd, b, sizeof b - 1, 0, reinterpret_cast<sockaddr*>(&from), &fl);
        if (n <= 0) continue;
        char fip[INET_ADDRSTRLEN];
        if (from.sin_family != AF_INET || !inet_ntop(AF_INET, &from.sin_addr, fip, sizeof fip) || router != fip) continue;
        std::string a(b, static_cast<size_t>(n));
        for (auto& ch : a) if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch + 32); // header names in any case
        auto i = a.find("\nlocation:");
        if (i == std::string::npos) continue;
        std::string orig(b, static_cast<size_t>(n));
        auto e = orig.find('\r', i + 10);
        location = orig.substr(i + 10, e == std::string::npos ? std::string::npos : e - i - 10);
        while (!location.empty() && location.front() == ' ') location.erase(0, 1);
        std::string lh, lp;
        uint16_t lport = 0;
        if (!split_url(location, lh, lport, lp) || lh != router) location.clear(); // its description is on the router itself
    }
    std::string dhost, dpath;
    uint16_t dport = 0;
    if (location.empty() || !split_url(location, dhost, dport, dpath)) return false;
    std::string desc = http(dhost, dport, "GET " + dpath + " HTTP/1.1\r\nHost: " + dhost + ":" + std::to_string(dport) + "\r\nConnection: close\r\n\r\n", cfg_.wait_ms);
    static const char* services[] = {"urn:schemas-upnp-org:service:WANIPConnection:2", "urn:schemas-upnp-org:service:WANIPConnection:1", "urn:schemas-upnp-org:service:WANPPPConnection:1"};
    for (const char* sv : services) {
        auto i = desc.find(std::string("<serviceType>") + sv + "</serviceType>");
        if (i == std::string::npos) continue;
        std::string ctl = between(desc, "<controlURL>", "</controlURL>", i);
        if (ctl.empty()) continue;
        std::string base = between(desc, "<URLBase>", "</URLBase>");
        if (ctl.compare(0, 7, "http://") == 0) control_url_ = ctl;
        else if (!base.empty()) control_url_ = (base.back() == '/' ? base.substr(0, base.size() - 1) : base) + (ctl.front() == '/' ? ctl : "/" + ctl);
        else control_url_ = "http://" + dhost + ":" + std::to_string(dport) + (ctl.front() == '/' ? ctl : "/" + ctl);
        service_ = sv;
        sockaddr_in router_at;
        if (v4(dhost, dport, router_at)) local_ip_ = local_ip_towards(router_at);
        std::string a = soap(control_url_, service_, "GetExternalIPAddress", "", cfg_.wait_ms);
        if (http_ok(a)) res_.external_ip = between(a, "<NewExternalIPAddress>", "</NewExternalIPAddress>");
        return !local_ip_.empty();
    }
    return false;
}

bool PortMapper::upnp_map(int lease_s) {
    auto args = [&](int lease) {
        std::string p = std::to_string(cfg_.port);
        return "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + p + "</NewExternalPort><NewProtocol>UDP</NewProtocol><NewInternalPort>" + p +
               "</NewInternalPort><NewInternalClient>" + local_ip_ + "</NewInternalClient><NewEnabled>1</NewEnabled>"
               "<NewPortMappingDescription>mp-server</NewPortMappingDescription><NewLeaseDuration>" + std::to_string(lease) + "</NewLeaseDuration>";
    };
    std::string a = soap(control_url_, service_, "AddPortMapping", args(lease_s), cfg_.wait_ms);
    bool lasting = lease_s == 0;
    if (!http_ok(a) && a.find("<errorCode>725</errorCode>") != std::string::npos) { a = soap(control_url_, service_, "AddPortMapping", args(0), cfg_.wait_ms); lasting = true; } // only lasting ones
    if (!http_ok(a)) {
        std::string code = between(a, "<errorCode>", "</errorCode>");
        res_.error = "UPnP: the router refused" + (code.empty() ? std::string{} : " (error " + code + ")");
        return false;
    }
    res_.external_port = cfg_.port;
    res_.lease_s = lasting ? 0 : lease_s;
    return true;
}

PortMapResult PortMapper::open(const PortMapConfig& cfg) {
    close();
    cfg_ = cfg;
    res_ = PortMapResult{};
    gateway_ = default_gateway();
    if (pmp(cfg_.lease_s, cfg_.map)) {
        res_.ok = true; res_.method = "NAT-PMP";
    } else if (upnp_find() && (!cfg_.map || upnp_map(cfg_.lease_s))) {
        res_.ok = true; res_.method = "UPnP";
    } else if (res_.error.empty()) {
        res_.error = "the router answered neither NAT-PMP nor UPnP (both may be switched off in its settings)";
    }
    if (!cfg_.map) res_.external_port = 0;
    if (res_.ok && cfg_.map) {
        write_state();
        if (cfg_.guard) start_guard();
    }
    return res_;
}

void PortMapper::write_state() const {
    if (cfg_.state_file.empty()) return;
    std::ofstream f(cfg_.state_file, std::ios::trunc);
    f << "mp-portmap 1\nmethod " << res_.method << "\nport " << cfg_.port << "\npmp " << (cfg_.pmp_target.empty() ? gateway_ + ":5351" : cfg_.pmp_target)
      << "\ncontrol " << control_url_ << "\nservice " << service_ << "\n";
}

bool PortMapper::cleanup(const std::string& state_file, int wait_ms) {
    std::ifstream f(state_file);
    std::string line, method, pmp_target, control, service;
    int port = 0;
    if (!f || !std::getline(f, line) || line != "mp-portmap 1") return false;
    while (std::getline(f, line)) {
        auto sp = line.find(' ');
        std::string k = line.substr(0, sp), v = sp == std::string::npos ? std::string{} : line.substr(sp + 1);
        if (k == "method") method = v; else if (k == "port") port = std::atoi(v.c_str()); else if (k == "pmp") pmp_target = v;
        else if (k == "control") control = v; else if (k == "service") service = v;
    }
    f.close();
    bool told = false;
    if (port > 0 && port < 65536 && (method == "NAT-PMP" || (method == "UPnP" && control.compare(0, 7, "http://") == 0))) {
        PortMapper pm;
        pm.cfg_.port = static_cast<uint16_t>(port); pm.cfg_.pmp_target = pmp_target; pm.cfg_.wait_ms = wait_ms; pm.cfg_.map = true;
        pm.control_url_ = control; pm.service_ = service;
        pm.res_.method = method;
        pm.remove();
        told = true;
    }
    std::remove(state_file.c_str());
    return told;
}

// The watcher: a copy of this process that holds one end of a pipe and nothing else. When
// the other end closes without the "done" byte, the server died: it removes the forwarding.
void PortMapper::start_guard() {
    int fds[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, fds) != 0) return;
    pid_t pid = ::fork();
    if (pid < 0) { ::close(fds[0]); ::close(fds[1]); return; }
    if (pid == 0) {
        ::setsid(); // Ctrl+C at the server's terminal is not for us
        for (int sig : {SIGINT, SIGTERM, SIGHUP, SIGPIPE}) ::signal(sig, SIG_IGN);
        int null = ::open("/dev/null", O_RDWR);
        for (int fd = 0; fd < 3; ++fd) if (null >= 0) ::dup2(null, fd);
        long max = ::sysconf(_SC_OPEN_MAX);
        for (int fd = 3; fd < (max > 0 && max < 65536 ? max : 65536); ++fd) if (fd != fds[0]) ::close(fd); // the server's socket above all
        char b;
        ssize_t n;
        do n = ::read(fds[0], &b, 1); while (n < 0 && errno == EINTR);
        if (n == 0) {
            remove();
            if (!cfg_.state_file.empty()) std::remove(cfg_.state_file.c_str());
        }
        ::_exit(0);
    }
    ::close(fds[0]);
    guard_fd_ = fds[1];
    guard_pid_ = pid;
}

void PortMapper::remove() {
    if (res_.method == "NAT-PMP") pmp(0, true);
    else soap(control_url_, service_, "DeletePortMapping", "<NewRemoteHost></NewRemoteHost><NewExternalPort>" + std::to_string(cfg_.port) + "</NewExternalPort><NewProtocol>UDP</NewProtocol>", cfg_.wait_ms);
}

bool PortMapper::renew() {
    if (!res_.ok || !cfg_.map) return false;
    return res_.method == "NAT-PMP" ? pmp(cfg_.lease_s, true) : upnp_map(cfg_.lease_s);
}

void PortMapper::close() {
    if (!res_.ok || !cfg_.map) return;
    remove();
    res_.ok = false;
    if (guard_fd_ >= 0) { // tell the watcher it is done, and wait for it to go
        char done = 1;
        ::send(guard_fd_, &done, 1, MSG_NOSIGNAL); // a watcher that is gone must not take the server with it
        ::close(guard_fd_);
        guard_fd_ = -1;
        int st;
        while (::waitpid(guard_pid_, &st, 0) < 0 && errno == EINTR) {}
        guard_pid_ = -1;
    }
    if (!cfg_.state_file.empty()) std::remove(cfg_.state_file.c_str());
}

} // namespace mp
