// Non-blocking UDP socket (Linux), IPv4 and IPv6. The transport below the protocol: no
// reliability, no encryption. Packets go out and come in in batches (sendmmsg, recvmmsg):
// one system call for up to 64 datagrams.
#pragma once
#include <arpa/inet.h>
#include <cerrno>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <memory>
#include <netdb.h>
#include <netinet/in.h>
#include <string>
#include <sys/socket.h>
#include <unistd.h>

namespace mp {

// An IPv6 address and port; an IPv4 address is kept in its mapped form (::ffff:a.b.c.d).
struct Addr {
    uint8_t ip[16] = {};
    uint16_t port = 0;  // network order
    uint32_t scope = 0; // for link-local IPv6
    bool operator==(const Addr& o) const { return port == o.port && scope == o.scope && std::memcmp(ip, o.ip, 16) == 0; }
    bool v4() const {
        static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
        return std::memcmp(ip, mapped, 12) == 0;
    }
    uint64_t hash() const {
        uint64_t a, b;
        std::memcpy(&a, ip, 8); std::memcpy(&b, ip + 8, 8);
        uint64_t x = a * 0x9E3779B97F4A7C15ull ^ (b + port) * 0xBF58476D1CE4E5B9ull ^ scope;
        return x ^ (x >> 29);
    }
};
struct AddrHash { size_t operator()(const Addr& a) const { return static_cast<size_t>(a.hash()); } };

inline void addr_from(const sockaddr_storage& ss, Addr& out) {
    out = Addr{};
    if (ss.ss_family == AF_INET) {
        const auto& s4 = reinterpret_cast<const sockaddr_in&>(ss);
        out.ip[10] = out.ip[11] = 0xFF;
        std::memcpy(out.ip + 12, &s4.sin_addr, 4);
        out.port = s4.sin_port;
    } else {
        const auto& s6 = reinterpret_cast<const sockaddr_in6&>(ss);
        std::memcpy(out.ip, &s6.sin6_addr, 16);
        out.port = s6.sin6_port;
        out.scope = s6.sin6_scope_id;
    }
}

// An address literal (1.2.3.4, ::1) or a host name.
inline bool parse_addr(const std::string& host, uint16_t port, Addr& out) {
    addrinfo hints{}, *res = nullptr;
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    hints.ai_flags = AI_NUMERICHOST;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0) {
        hints.ai_flags = 0;
        if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0) return false;
    }
    sockaddr_storage ss{};
    std::memcpy(&ss, res->ai_addr, res->ai_addrlen);
    freeaddrinfo(res);
    addr_from(ss, out);
    out.port = htons(port);
    return true;
}

// "1.2.3.4:30120", "host.name:30120" or "[::1]:30120".
inline bool split_endpoint(const std::string& text, std::string& host, uint16_t& port) {
    auto colon = text.rfind(':');
    if (colon == std::string::npos || colon + 1 >= text.size()) return false;
    host = text.substr(0, colon);
    if (host.size() >= 2 && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    else if (host.find(':') != std::string::npos) return false; // a bare IPv6 address needs the brackets
    int p = std::atoi(text.c_str() + colon + 1);
    if (host.empty() || p <= 0 || p > 65535) return false;
    port = static_cast<uint16_t>(p);
    return true;
}
inline bool parse_endpoint(const std::string& text, Addr& out) {
    std::string host;
    uint16_t port = 0;
    return split_endpoint(text, host, port) && parse_addr(host, port, out);
}

class UdpSocket {
public:
    static constexpr int kBatch = 64;
    static constexpr size_t kMaxPacket = 1500;

    UdpSocket() = default;
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;
    ~UdpSocket() { if (fd_ >= 0) ::close(fd_); }

    // bind_ip "" or "::": every address, IPv4 and IPv6 (IPv4 only where the machine has no IPv6).
    // An IPv4 literal: that address only. An IPv6 literal: that address. port 0: any free port.
    bool open(const std::string& bind_ip, uint16_t port) {
        if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
        sockaddr_storage ss{};
        socklen_t len = 0;
        in_addr a4{};
        in6_addr a6{};
        if (bind_ip.empty() || bind_ip == "::") {
            if (make(AF_INET6)) { auto& s = reinterpret_cast<sockaddr_in6&>(ss); s.sin6_family = AF_INET6; s.sin6_port = htons(port); len = sizeof s; }
            else if (make(AF_INET)) { auto& s = reinterpret_cast<sockaddr_in&>(ss); s.sin_family = AF_INET; s.sin_port = htons(port); len = sizeof s; }
            else return false;
        } else if (inet_pton(AF_INET, bind_ip.c_str(), &a4) == 1) {
            if (!make(AF_INET)) return false;
            auto& s = reinterpret_cast<sockaddr_in&>(ss); s.sin_family = AF_INET; s.sin_port = htons(port); s.sin_addr = a4; len = sizeof s;
        } else if (inet_pton(AF_INET6, bind_ip.c_str(), &a6) == 1) {
            if (!make(AF_INET6)) return false;
            auto& s = reinterpret_cast<sockaddr_in6&>(ss); s.sin6_family = AF_INET6; s.sin6_port = htons(port); s.sin6_addr = a6; len = sizeof s;
        } else return false;
        if (::bind(fd_, reinterpret_cast<sockaddr*>(&ss), len) != 0) return false;
        socklen_t got = sizeof ss;
        getsockname(fd_, reinterpret_cast<sockaddr*>(&ss), &got);
        port_ = ntohs(family_ == AF_INET ? reinterpret_cast<sockaddr_in&>(ss).sin_port : reinterpret_cast<sockaddr_in6&>(ss).sin6_port);
        return true;
    }

    // One datagram: bytes received, or -1 when nothing is waiting.
    int recv(uint8_t* buf, size_t cap, Addr& from) {
        sockaddr_storage ss{};
        socklen_t len = sizeof ss;
        ssize_t n = ::recvfrom(fd_, buf, cap, 0, reinterpret_cast<sockaddr*>(&ss), &len);
        if (n < 0) return -1;
        addr_from(ss, from);
        return static_cast<int>(n);
    }
    // Up to kBatch datagrams in one system call. Returns how many; read them with data/size/from.
    int recv_batch() {
        if (!rx_) rx_ = std::make_unique<Batch>();
        Batch& b = *rx_;
        for (int i = 0; i < kBatch; ++i) {
            b.iov[i] = {b.data[i], kMaxPacket};
            b.hdr[i].msg_hdr = msghdr{};
            b.hdr[i].msg_hdr.msg_name = &b.addr[i];
            b.hdr[i].msg_hdr.msg_namelen = sizeof b.addr[i];
            b.hdr[i].msg_hdr.msg_iov = &b.iov[i];
            b.hdr[i].msg_hdr.msg_iovlen = 1;
        }
        int n = ::recvmmsg(fd_, b.hdr, kBatch, 0, nullptr);
        return n < 0 ? 0 : n;
    }
    const uint8_t* data(int i) const { return rx_->data[i]; }
    size_t size(int i) const { return rx_->hdr[i].msg_len; }
    Addr from(int i) const { Addr a; addr_from(rx_->addr[i], a); return a; }

    bool send(const uint8_t* buf, size_t len, const Addr& to) {
        sockaddr_storage ss{};
        socklen_t sl = fill(ss, to);
        return sl && ::sendto(fd_, buf, len, 0, reinterpret_cast<sockaddr*>(&ss), sl) == static_cast<ssize_t>(len);
    }
    // Queued: goes out with the next flush(), or by itself when the batch is full.
    void queue(const uint8_t* buf, size_t len, const Addr& to) {
        if (len == 0 || len > kMaxPacket) return;
        if (!tx_) tx_ = std::make_unique<Batch>();
        if (tx_n_ == kBatch) flush();
        Batch& b = *tx_;
        socklen_t sl = fill(b.addr[tx_n_], to);
        if (!sl) return;
        std::memcpy(b.data[tx_n_], buf, len);
        b.iov[tx_n_] = {b.data[tx_n_], len};
        b.hdr[tx_n_].msg_hdr = msghdr{};
        b.hdr[tx_n_].msg_hdr.msg_name = &b.addr[tx_n_];
        b.hdr[tx_n_].msg_hdr.msg_namelen = sl;
        b.hdr[tx_n_].msg_hdr.msg_iov = &b.iov[tx_n_];
        b.hdr[tx_n_].msg_hdr.msg_iovlen = 1;
        tx_n_++;
    }
    void flush() {
        int done = 0;
        while (done < tx_n_) {
            int n = ::sendmmsg(fd_, tx_->hdr + done, static_cast<unsigned>(tx_n_ - done), 0);
            if (n <= 0) { // the send buffer is full, or this one address cannot be reached: that one packet is lost,
                          // as UDP allows, and the rest still get their try (the buffer drains as we go)
                done++;
                dropped_++;
                continue;
            }
            done += n;
        }
        tx_n_ = 0;
    }
    int fd() const { return fd_; }
    uint16_t port() const { return port_; }
    uint64_t dropped() const { return dropped_; } // queued packets the system would not take

private:
    struct Batch {
        mmsghdr hdr[kBatch];
        iovec iov[kBatch];
        sockaddr_storage addr[kBatch];
        uint8_t data[kBatch][kMaxPacket];
    };
    bool make(int family) {
        fd_ = ::socket(family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd_ < 0) return false;
        family_ = family;
        int big = 4 << 20, off = 0;
        setsockopt(fd_, SOL_SOCKET, SO_RCVBUF, &big, sizeof big);
        setsockopt(fd_, SOL_SOCKET, SO_SNDBUF, &big, sizeof big);
        if (family == AF_INET6) setsockopt(fd_, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof off); // IPv4 clients too
        return true;
    }
    socklen_t fill(sockaddr_storage& ss, const Addr& to) const {
        if (family_ == AF_INET) {
            if (!to.v4()) return 0;
            auto& s = reinterpret_cast<sockaddr_in&>(ss);
            s = sockaddr_in{};
            s.sin_family = AF_INET;
            std::memcpy(&s.sin_addr, to.ip + 12, 4);
            s.sin_port = to.port;
            return sizeof s;
        }
        auto& s = reinterpret_cast<sockaddr_in6&>(ss);
        s = sockaddr_in6{};
        s.sin6_family = AF_INET6;
        std::memcpy(&s.sin6_addr, to.ip, 16);
        s.sin6_port = to.port;
        s.sin6_scope_id = to.scope;
        return sizeof s;
    }

    int fd_ = -1, family_ = AF_INET;
    uint16_t port_ = 0;
    std::unique_ptr<Batch> rx_, tx_;
    int tx_n_ = 0;
    uint64_t dropped_ = 0;
};

} // namespace mp
